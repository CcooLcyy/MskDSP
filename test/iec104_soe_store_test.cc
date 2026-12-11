#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "IEC104SoeStore.h"

namespace {
class ScopedSoeTempDir {
public:
  ScopedSoeTempDir() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::current_path() / ("iec104_soe_store_test_" + std::to_string(now));
    std::filesystem::create_directories(path_);
  }

  ~ScopedSoeTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path &path() const { return path_; }

private:
  std::filesystem::path path_;
};
}  // 匿名命名空间结束

// 验证：每条连接独立保留最近 8000 条 SOE，第 8001 条只覆盖本连接最旧记录。
TEST(IEC104SoeStoreTest, RetainsLatestEightThousandEventsPerConnection) {
  ScopedSoeTempDir dir;
  IEC104::IEC104SoeStore store(dir.path() / "config.db");

  IEC104::SoeAppendResult appendResult;
  for (uint32_t i = 0; i < IEC104::IEC104SoeStore::kCapacityPerConnection + 1; ++i) {
    ASSERT_TRUE(store.Append("channel-a", 100 + i, (i % 2) != 0, 1700000000000LL + i,
                             static_cast<uint8_t>(i & 0xFF), &appendResult)
                    .ok());
  }
  EXPECT_EQ(appendResult.record.eventSequence, IEC104::IEC104SoeStore::kCapacityPerConnection + 1);
  EXPECT_EQ(appendResult.overwrittenCount, 1u);
  EXPECT_EQ(appendResult.overwrittenUnacknowledgedCount, 1u);

  ASSERT_TRUE(store.Append("channel-b", 7, true, 1700000001000LL, 0x80, &appendResult).ok());
  EXPECT_EQ(appendResult.record.eventSequence, 1u);
  EXPECT_EQ(appendResult.overwrittenCount, 0u);

  std::vector<IEC104::SoeRecord> channelA;
  ASSERT_TRUE(store.LoadRecent("channel-a", &channelA).ok());
  ASSERT_EQ(channelA.size(), IEC104::IEC104SoeStore::kCapacityPerConnection);
  EXPECT_EQ(channelA.front().eventSequence, 2u);
  EXPECT_EQ(channelA.front().ioa, 101u);
  EXPECT_EQ(channelA.back().eventSequence, IEC104::IEC104SoeStore::kCapacityPerConnection + 1);

  std::vector<IEC104::SoeRecord> channelB;
  ASSERT_TRUE(store.LoadRecent("channel-b", &channelB).ok());
  ASSERT_EQ(channelB.size(), 1u);
  EXPECT_EQ(channelB.front().eventSequence, 1u);
  EXPECT_EQ(channelB.front().ioa, 7u);
}

// 验证：重开数据库后保留事件字段和确认状态，补传只取指定批次未确认的事件并按序返回。
TEST(IEC104SoeStoreTest, PersistsAcknowledgementAndEventFieldsAcrossRestart) {
  ScopedSoeTempDir dir;
  const auto databasePath = dir.path() / "config.db";

  {
    IEC104::IEC104SoeStore store(databasePath);
    IEC104::SoeAppendResult result;
    ASSERT_TRUE(store.Append("channel", 11, false, 1700000000001LL, 0x00, &result, 1).ok());
    ASSERT_TRUE(store.Append("channel", 12, true, 1700000000002LL, 0x80, &result, 1).ok());
    ASSERT_TRUE(store.Append("channel", 13, false, 1700000000003LL, 0x40, &result, 2).ok());
    ASSERT_TRUE(store.Append("channel", 14, true, 1700000000004LL, 0, &result, 2).ok());
    ASSERT_TRUE(store.Append("channel", 15, false, 1700000000005LL, 0).ok());
    ASSERT_TRUE(store.Append("channel", 16, true, 1700000000006LL, 0, &result, 1).ok());

    const std::array<uint64_t, 2> acknowledged{1, 3};
    ASSERT_TRUE(store.MarkAcknowledged("channel", acknowledged).ok());
  }

  IEC104::IEC104SoeStore restored(databasePath);
  std::vector<IEC104::SoeRecord> history;
  ASSERT_TRUE(restored.LoadRecent("channel", &history).ok());
  ASSERT_EQ(history.size(), 6u);
  EXPECT_TRUE(history[0].acknowledged);
  EXPECT_FALSE(history[1].acknowledged);
  EXPECT_TRUE(history[2].acknowledged);
  EXPECT_EQ(history[1].ioa, 12u);
  EXPECT_TRUE(history[1].state);
  EXPECT_EQ(history[1].tsMs, 1700000000002LL);
  EXPECT_EQ(history[1].quality, 0x80);

  std::vector<IEC104::SoeRecord> pending;
  ASSERT_TRUE(restored.LoadUnacknowledged("channel", &pending).ok());
  ASSERT_EQ(pending.size(), 4u);
  EXPECT_EQ(pending[2].eventSequence, 5u);

  ASSERT_TRUE(restored.LoadReplayable("channel", 1, &pending).ok());
  ASSERT_EQ(pending.size(), 2u);
  EXPECT_EQ(pending[0].eventSequence, 2u);
  EXPECT_EQ(pending[1].eventSequence, 6u);
  ASSERT_TRUE(restored.LoadReplayable("channel", 2, &pending).ok());
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending.front().eventSequence, 4u);
  ASSERT_TRUE(restored.LoadReplayable("channel", 0, &pending).ok());
  EXPECT_TRUE(pending.empty());

  IEC104::SoeAppendResult continued;
  ASSERT_TRUE(restored.Append("channel", 17, true, 1700000000007LL, 0, &continued).ok());
  EXPECT_EQ(continued.record.eventSequence, 7u);
}

// 验证：升级旧表时保留事件和序号，原有未确认记录只保留为历史。
TEST(IEC104SoeStoreTest, MigratesLegacyHistoryWithoutMakingItReplayable) {
  ScopedSoeTempDir dir;
  const auto databasePath = dir.path() / "config.db";
  {
    sqlite3 *db = nullptr;
    const int rc = sqlite3_open(databasePath.string().c_str(), &db);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(db, sqlite3_close);
    ASSERT_EQ(rc, SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(connection.get(), R"sql(
CREATE TABLE iec104_soe_connections (
  conn_name TEXT NOT NULL PRIMARY KEY,
  next_sequence INTEGER NOT NULL CHECK(next_sequence >= 1)
);
CREATE TABLE iec104_soe_events (
  conn_name TEXT NOT NULL,
  event_sequence INTEGER NOT NULL CHECK(event_sequence >= 1),
  ioa INTEGER NOT NULL CHECK(ioa >= 0 AND ioa <= 16777215),
  bool_value INTEGER NOT NULL CHECK(bool_value IN (0, 1)),
  ts_ms INTEGER NOT NULL,
  quality INTEGER NOT NULL CHECK(quality >= 0 AND quality <= 255),
  acknowledged INTEGER NOT NULL DEFAULT 0 CHECK(acknowledged IN (0, 1)),
  PRIMARY KEY(conn_name, event_sequence),
  FOREIGN KEY(conn_name) REFERENCES iec104_soe_connections(conn_name)
    ON UPDATE CASCADE ON DELETE CASCADE
);
CREATE INDEX idx_iec104_soe_events_unacknowledged
ON iec104_soe_events(conn_name, acknowledged, event_sequence);
INSERT INTO iec104_soe_connections VALUES('channel', 2);
INSERT INTO iec104_soe_events VALUES('channel', 1, 11, 1, 1700000000001, 0, 0);
)sql", nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(connection.get());
  }

  IEC104::IEC104SoeStore store(databasePath);
  std::vector<IEC104::SoeRecord> pending;
  ASSERT_TRUE(store.LoadReplayable("channel", 1, &pending).ok());
  EXPECT_TRUE(pending.empty());

  ASSERT_TRUE(store.Append("channel", 12, false, 1700000000002LL, 0, nullptr, 1).ok());
  ASSERT_TRUE(store.LoadReplayable("channel", 1, &pending).ok());
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending.front().eventSequence, 2u);

  IEC104::SoeQueryResult history;
  ASSERT_TRUE(store.Query("channel", {}, &history).ok());
  ASSERT_EQ(history.records.size(), 2u);
  EXPECT_EQ(history.totalCount, 2u);
  EXPECT_EQ(history.unacknowledgedCount, 2u);
  EXPECT_EQ(history.records.back().eventSequence, 1u);
  EXPECT_EQ(history.records.back().ioa, 11u);
}

// 验证：链路改名会迁移 SOE 与序号进度，链路删除会清理历史和序号进度。
TEST(IEC104SoeStoreTest, RenamesAndDeletesConnectionHistory) {
  ScopedSoeTempDir dir;
  IEC104::IEC104SoeStore store(dir.path() / "config.db");
  IEC104::SoeAppendResult result;
  ASSERT_TRUE(store.Append("old-name", 1, true, 1700000000000LL, 0, &result).ok());

  ASSERT_TRUE(store.RenameConnection("old-name", "new-name").ok());
  std::vector<IEC104::SoeRecord> history;
  ASSERT_TRUE(store.LoadRecent("old-name", &history).ok());
  EXPECT_TRUE(history.empty());
  ASSERT_TRUE(store.LoadRecent("new-name", &history).ok());
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history.front().connName, "new-name");

  ASSERT_TRUE(store.Append("new-name", 2, false, 1700000000001LL, 0, &result).ok());
  EXPECT_EQ(result.record.eventSequence, 2u);
  ASSERT_TRUE(store.DeleteConnection("new-name").ok());
  ASSERT_TRUE(store.LoadRecent("new-name", &history).ok());
  EXPECT_TRUE(history.empty());

  ASSERT_TRUE(store.Append("new-name", 3, true, 1700000000002LL, 0, &result).ok());
  EXPECT_EQ(result.record.eventSequence, 1u);
}

// 验证：SOE 查询支持时间、IOA、确认状态筛选及向更早事件翻页，并返回正确统计值。
TEST(IEC104SoeStoreTest, QueriesHistoryWithFiltersAndCursor) {
  ScopedSoeTempDir dir;
  IEC104::IEC104SoeStore store(dir.path() / "config.db");
  IEC104::SoeAppendResult result;
  ASSERT_TRUE(store.Append("channel", 10, false, 1000, 0x01, &result).ok());
  ASSERT_TRUE(store.Append("channel", 11, true, 2000, 0x02, &result).ok());
  ASSERT_TRUE(store.Append("channel", 10, true, 3000, 0x03, &result).ok());
  ASSERT_TRUE(store.Append("channel", 12, false, 4000, 0x04, &result).ok());
  const std::array<uint64_t, 2> acknowledged{2, 4};
  ASSERT_TRUE(store.MarkAcknowledged("channel", acknowledged).ok());

  IEC104::SoeQueryOptions options;
  options.pageSize = 2;
  IEC104::SoeQueryResult page;
  ASSERT_TRUE(store.Query("channel", options, &page).ok());
  ASSERT_EQ(page.records.size(), 2u);
  EXPECT_EQ(page.records[0].eventSequence, 4u);
  EXPECT_EQ(page.records[1].eventSequence, 3u);
  EXPECT_TRUE(page.hasMore);
  ASSERT_TRUE(page.nextEventSequence.has_value());
  EXPECT_EQ(page.nextEventSequence.value(), 3u);
  EXPECT_EQ(page.totalCount, 4u);
  EXPECT_EQ(page.unacknowledgedCount, 2u);

  options.beforeEventSequence = page.nextEventSequence;
  ASSERT_TRUE(store.Query("channel", options, &page).ok());
  ASSERT_EQ(page.records.size(), 2u);
  EXPECT_EQ(page.records[0].eventSequence, 2u);
  EXPECT_EQ(page.records[1].eventSequence, 1u);
  EXPECT_FALSE(page.hasMore);
  EXPECT_FALSE(page.nextEventSequence.has_value());

  options = {};
  options.ioa = 10;
  options.startTsMs = 1500;
  options.endTsMs = 3500;
  options.acknowledgedFilter = IEC104::SoeAcknowledgedFilter::kUnacknowledged;
  ASSERT_TRUE(store.Query("channel", options, &page).ok());
  ASSERT_EQ(page.records.size(), 1u);
  EXPECT_EQ(page.records.front().eventSequence, 3u);
  EXPECT_EQ(page.totalCount, 1u);
  EXPECT_EQ(page.unacknowledgedCount, 1u);
}

// 验证：SOE 查询拒绝空连接名、非法时间范围、非法页大小和零游标。
TEST(IEC104SoeStoreTest, RejectsInvalidQueryOptions) {
  ScopedSoeTempDir dir;
  IEC104::IEC104SoeStore store(dir.path() / "config.db");
  IEC104::SoeQueryOptions options;
  IEC104::SoeQueryResult result;

  EXPECT_EQ(store.Query("", options, &result).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  options.startTsMs = 20;
  options.endTsMs = 10;
  EXPECT_EQ(store.Query("channel", options, &result).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  options = {};
  options.pageSize = IEC104::IEC104SoeStore::kCapacityPerConnection + 1;
  EXPECT_EQ(store.Query("channel", options, &result).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  options = {};
  options.beforeEventSequence = 0;
  EXPECT_EQ(store.Query("channel", options, &result).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}
