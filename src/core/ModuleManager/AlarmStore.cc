#include "AlarmStore.h"

#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#include <sqlite3.h>

namespace mskdsp::alarm {
namespace {

constexpr std::uint32_t kDefaultLimit = 50;
constexpr std::uint32_t kMaxLimit = 200;
constexpr auto kMaxId = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

constexpr auto kSchema = R"sql(
CREATE TABLE IF NOT EXISTS alarm_sources (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  module TEXT NOT NULL,
  connection TEXT NOT NULL,
  UNIQUE(module, connection)
);
CREATE TABLE IF NOT EXISTS alarms (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  source_id INTEGER NOT NULL,
  module TEXT NOT NULL,
  connection TEXT NOT NULL,
  kind INTEGER NOT NULL,
  opened_at_ms INTEGER NOT NULL,
  last_at_ms INTEGER NOT NULL,
  occurrences INTEGER NOT NULL,
  detail TEXT NOT NULL,
  closed_at_ms INTEGER NOT NULL DEFAULT 0,
  end_reason INTEGER NOT NULL DEFAULT 0,
  acknowledged_at_ms INTEGER NOT NULL DEFAULT 0,
  acknowledged_by TEXT NOT NULL DEFAULT ''
);
CREATE UNIQUE INDEX IF NOT EXISTS alarms_open_source
  ON alarms(source_id) WHERE closed_at_ms = 0;
CREATE INDEX IF NOT EXISTS alarms_open_id ON alarms(id) WHERE closed_at_ms = 0;
CREATE INDEX IF NOT EXISTS alarms_module_id ON alarms(module, id);
)sql";

constexpr auto kRecordColumns =
    "id, module, connection, kind, opened_at_ms, last_at_ms, occurrences, detail, "
    "closed_at_ms, end_reason, acknowledged_at_ms, acknowledged_by";

void Check(sqlite3* db, int result, int expected = SQLITE_OK) {
  if (result != expected) {
    throw std::runtime_error(db ? sqlite3_errmsg(db) : sqlite3_errstr(result));
  }
}

void Execute(sqlite3* db, const char* sql) {
  Check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

class Statement {
public:
  Statement(sqlite3* db, const char* sql) : db_(db) {
    Check(db_, sqlite3_prepare_v2(db_, sql, -1, &statement_, nullptr));
  }
  ~Statement() { sqlite3_finalize(statement_); }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  void Bind(int index, std::int64_t value) {
    Check(db_, sqlite3_bind_int64(statement_, index, value));
  }

  void Bind(int index, std::string_view value) {
    const char* data = value.empty() ? "" : value.data();
    Check(db_, sqlite3_bind_text64(statement_, index, data, value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
  }

  bool Next() {
    const int result = sqlite3_step(statement_);
    if (result == SQLITE_ROW) {
      return true;
    }
    Check(db_, result, SQLITE_DONE);
    return false;
  }

  void Run() { Check(db_, sqlite3_step(statement_), SQLITE_DONE); }

  std::int64_t Integer(int column) const { return sqlite3_column_int64(statement_, column); }

  std::string Text(int column) const {
    const auto* text = sqlite3_column_text(statement_, column);
    return text ? std::string(reinterpret_cast<const char*>(text), sqlite3_column_bytes(statement_, column))
                : std::string{};
  }

private:
  sqlite3* db_;
  sqlite3_stmt* statement_{nullptr};
};

class Transaction {
public:
  explicit Transaction(sqlite3* db) : db_(db) { Execute(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!committed_) {
      (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  void Commit() {
    Execute(db_, "COMMIT");
    committed_ = true;
  }

private:
  sqlite3* db_;
  bool committed_{false};
};

void ReadRecord(const Statement& row, AlarmProto::AlarmRecord* record) {
  record->set_id(row.Integer(0));
  record->set_module(row.Text(1));
  record->set_connection(row.Text(2));
  record->set_kind(static_cast<AlarmProto::AlarmKind>(row.Integer(3)));
  record->set_opened_at_ms(row.Integer(4));
  record->set_last_at_ms(row.Integer(5));
  record->set_occurrences(row.Integer(6));
  record->set_detail(row.Text(7));
  record->set_closed_at_ms(row.Integer(8));
  record->set_end_reason(static_cast<AlarmProto::AlarmEndReason>(row.Integer(9)));
  record->set_acknowledged_at_ms(row.Integer(10));
  record->set_acknowledged_by(row.Text(11));
}

}  // namespace

AlarmStore::AlarmStore(std::filesystem::path path) : path_(std::move(path)) {}

AlarmStore::~AlarmStore() {
  if (db_) {
    sqlite3_close(db_);
  }
}

void AlarmStore::Open() {
  if (db_) {
    return;
  }
  if (!path_.parent_path().empty()) {
    std::filesystem::create_directories(path_.parent_path());
  }
  sqlite3* handle = nullptr;
  const auto path = path_.string();
  const int result = sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  try {
    Check(handle, result);
    Check(handle, sqlite3_busy_timeout(handle, 1000));
    Execute(handle, "PRAGMA journal_mode=WAL");
    Execute(handle, kSchema);
    db_ = handle;
  } catch (...) {
    if (handle) {
      sqlite3_close(handle);
    }
    throw;
  }
}

template <typename Action>
grpc::Status AlarmStore::WithDatabase(Action action) {
  std::lock_guard lock(mutex_);
  try {
    Open();
    return action(db_);
  } catch (const std::exception& error) {
    return {grpc::StatusCode::INTERNAL, std::string("告警数据库操作失败: ") + error.what()};
  }
}

grpc::Status AlarmStore::Raise(std::string_view module, std::string_view connection, Kind kind,
                              std::string_view detail, std::int64_t time, std::uint64_t occurrences) {
  return WithDatabase([&](sqlite3* db) {
    Transaction transaction(db);
    Statement source(db, "INSERT INTO alarm_sources(module, connection) VALUES(?1, ?2) "
                         "ON CONFLICT(module, connection) DO NOTHING");
    source.Bind(1, module);
    source.Bind(2, connection);
    source.Run();
    Statement record(db, R"sql(
INSERT INTO alarms(source_id, module, connection, kind, opened_at_ms, last_at_ms, occurrences, detail)
SELECT id, module, connection, ?3, ?4, ?4, ?5, ?6
FROM alarm_sources WHERE module = ?1 AND connection = ?2
ON CONFLICT(source_id) WHERE closed_at_ms = 0 DO UPDATE SET
  detail = CASE WHEN excluded.kind = alarms.kind AND excluded.last_at_ms >= alarms.last_at_ms
                THEN excluded.detail ELSE alarms.detail END,
  last_at_ms = max(alarms.last_at_ms, excluded.last_at_ms),
  occurrences = alarms.occurrences + excluded.occurrences
)sql");
    record.Bind(1, module);
    record.Bind(2, connection);
    record.Bind(3, static_cast<int>(kind));
    record.Bind(4, time);
    record.Bind(5, static_cast<std::int64_t>(occurrences));
    record.Bind(6, detail);
    record.Run();
    transaction.Commit();
    return grpc::Status::OK;
  });
}

grpc::Status AlarmStore::Close(std::string_view module, std::string_view connection, Kind kind,
                              EndReason reason, std::int64_t time) {
  return WithDatabase([&](sqlite3* db) {
    Statement update(db, R"sql(
UPDATE alarms SET closed_at_ms = max(last_at_ms, ?4), end_reason = ?5
WHERE source_id = (SELECT id FROM alarm_sources WHERE module = ?1 AND connection = ?2)
  AND kind = ?3 AND closed_at_ms = 0
)sql");
    update.Bind(1, module);
    update.Bind(2, connection);
    update.Bind(3, static_cast<int>(kind));
    update.Bind(4, time);
    update.Bind(5, static_cast<int>(reason));
    update.Run();
    return grpc::Status::OK;
  });
}

grpc::Status AlarmStore::RenameSource(std::string_view module, std::string_view oldName, std::string_view newName) {
  return WithDatabase([&](sqlite3* db) {
    Transaction transaction(db);
    Statement records(db, R"sql(
UPDATE alarms SET connection = ?3
WHERE source_id = (SELECT id FROM alarm_sources WHERE module = ?1 AND connection = ?2)
  AND closed_at_ms = 0
)sql");
    records.Bind(1, module);
    records.Bind(2, oldName);
    records.Bind(3, newName);
    records.Run();
    Statement source(db, "UPDATE alarm_sources SET connection = ?3 WHERE module = ?1 AND connection = ?2");
    source.Bind(1, module);
    source.Bind(2, oldName);
    source.Bind(3, newName);
    source.Run();
    transaction.Commit();
    return grpc::Status::OK;
  });
}

grpc::Status AlarmStore::DeleteSource(std::string_view module, std::string_view connection, std::int64_t time) {
  return WithDatabase([&](sqlite3* db) {
    Transaction transaction(db);
    Statement records(db, R"sql(
UPDATE alarms SET closed_at_ms = max(last_at_ms, ?3), end_reason = ?4
WHERE source_id = (SELECT id FROM alarm_sources WHERE module = ?1 AND connection = ?2)
  AND closed_at_ms = 0
)sql");
    records.Bind(1, module);
    records.Bind(2, connection);
    records.Bind(3, time);
    records.Bind(4, static_cast<int>(EndReason::Stopped));
    records.Run();
    Statement source(db, "DELETE FROM alarm_sources WHERE module = ?1 AND connection = ?2");
    source.Bind(1, module);
    source.Bind(2, connection);
    source.Run();
    transaction.Commit();
    return grpc::Status::OK;
  });
}

grpc::Status AlarmStore::List(const AlarmProto::ListAlarmsRequest& request, AlarmProto::ListAlarmsResponse* response) {
  if (request.limit() > kMaxLimit || request.before_id() > kMaxId || request.from_ms() < 0 || request.to_ms() < 0 ||
      (request.to_ms() != 0 && request.to_ms() <= request.from_ms())) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "告警时间范围、游标或页长无效"};
  }
  const auto limit = request.limit() == 0 ? kDefaultLimit : request.limit();
  response->Clear();
  return WithDatabase([&](sqlite3* db) {
    std::string sql = std::string("SELECT ") + kRecordColumns + " FROM alarms WHERE ";
    // 进行中查询使用部分索引，避免扫描已结束的旧记录。
    if (request.active_only()) {
      sql += "closed_at_ms = 0 AND ";
    }
    sql += R"sql(
  (?1 = '' OR module = ?1) AND (?2 = 0 OR opened_at_ms >= ?2)
  AND (?3 = 0 OR opened_at_ms < ?3) AND id <= ?4
ORDER BY id DESC LIMIT ?5
)sql";
    Statement list(db, sql.c_str());
    list.Bind(1, request.module());
    list.Bind(2, request.from_ms());
    list.Bind(3, request.to_ms());
    list.Bind(4, static_cast<std::int64_t>(request.before_id() == 0 ? kMaxId : request.before_id() - 1));
    list.Bind(5, static_cast<std::int64_t>(limit) + 1);
    while (list.Next()) {
      if (response->alarms_size() == static_cast<int>(limit)) {
        response->set_next_before_id(response->alarms(response->alarms_size() - 1).id());
        break;
      }
      ReadRecord(list, response->add_alarms());
    }
    return grpc::Status::OK;
  });
}

grpc::Status AlarmStore::Acknowledge(std::uint64_t id, std::string_view operatorName, std::int64_t time,
                                    AlarmProto::AlarmRecord* response) {
  if (id == 0 || id > kMaxId || operatorName.size() > 128 ||
      operatorName.find_first_not_of(" \t\r\n") == std::string_view::npos) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "告警编号或确认人无效"};
  }
  response->Clear();
  return WithDatabase([&](sqlite3* db) -> grpc::Status {
    Transaction transaction(db);
    Statement update(db, "UPDATE alarms SET acknowledged_by = ?2, acknowledged_at_ms = max(opened_at_ms, ?3) "
                         "WHERE id = ?1 AND acknowledged_at_ms = 0");
    update.Bind(1, static_cast<std::int64_t>(id));
    update.Bind(2, operatorName);
    update.Bind(3, time);
    update.Run();
    const std::string sql = std::string("SELECT ") + kRecordColumns + " FROM alarms WHERE id = ?1";
    {
      Statement select(db, sql.c_str());
      select.Bind(1, static_cast<std::int64_t>(id));
      if (!select.Next()) {
        return {grpc::StatusCode::NOT_FOUND, "告警记录不存在"};
      }
      ReadRecord(select, response);
    }
    transaction.Commit();
    return grpc::Status::OK;
  });
}

}  // namespace mskdsp::alarm
