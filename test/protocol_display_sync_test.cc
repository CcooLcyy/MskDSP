#include <gtest/gtest.h>

#include <type_traits>
#include <string>
#include <functional>
#include <vector>

#include "DLT645.pb.h"
#include "DisplayTransport.hpp"
#include "IEC104.pb.h"
#include "LinkChanges.hpp"
#include "ModbusRTU.pb.h"
#include "ModbusTCP.pb.h"
#include "PointTablePage.hpp"

namespace {
using mskdsp::display::LinkSnapshots;
using ModbusRTUProto::LinkInfo;
using ModbusRTUProto::ListLinkChangesResponse;
using ModbusRTUProto::ListLinksResponse;

// 验证从中段跳到末页时复用当前条件的行索引，只将命中的页转换为响应。
TEST(ProtocolDisplaySync, ReusesPointIndexAndBoundsProjection) {
  mskdsp::display::PointPageIndex<int> index;
  std::vector<int> rows;
  for (int n = 0; n < 50000; ++n) rows.push_back(n);
  ModbusRTUProto::PointPageQuery page;
  ModbusRTUProto::PointPageInfo info;
  int scanned = 0;
  std::vector<int> emitted;
  auto read = [&] {
    emitted.clear();
    return index.Read(page, rows, std::identity{},
        [&](int n) { ++scanned; return n % 2 == 0; },
        std::less<>{}, [&](int n) { emitted.push_back(n); }, &info);
  };
  page.set_offset(17000);
  EXPECT_EQ(read().error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  page.set_limit(1001);
  EXPECT_EQ(read().error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(scanned, 0);
  page.set_limit(2);
  ASSERT_TRUE(read().ok());
  EXPECT_EQ(info.unfiltered_total(), 50000u);
  EXPECT_EQ(info.total(), 25000u);
  EXPECT_EQ(info.offset(), 17000u);
  EXPECT_EQ(emitted, (std::vector<int>{34000, 34002}));
  page.set_offset(24999);
  page.set_limit(1000);
  ASSERT_TRUE(read().ok());
  EXPECT_EQ(emitted, (std::vector<int>{49998}));
  page.set_offset(0xffffffffu);
  ASSERT_TRUE(read().ok());
  EXPECT_TRUE(emitted.empty());
  EXPECT_EQ(info.total(), 25000u);
  EXPECT_EQ(scanned, 50000);
  page.set_search("新条件");
  ASSERT_TRUE(read().ok());
  EXPECT_EQ(scanned, 100000);
  page.set_sort("非法");
  EXPECT_EQ(read().error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(scanned, 100000);
}

template <typename List, typename Changes>
void CheckListChanges() {
  List all;
  auto* first = all.add_links();
  first->set_conn_id(7);
  first->mutable_config()->set_conn_name("串口");
  first->set_last_error("通信中断");
  auto* second = all.add_links();
  second->set_conn_id(8);
  second->mutable_config()->set_conn_name("备用");
  LinkSnapshots<std::remove_pointer_t<decltype(first)>> views;
  Changes initial;
  views.Build("", all.links(), initial);
  ASSERT_TRUE(initial.full());
  ASSERT_EQ(initial.links_size(), 2);
  ASSERT_FALSE(initial.cursor().empty());
  EXPECT_TRUE(initial.links(0).has_config());

  all.mutable_links()->SwapElements(0, 1);
  Changes unchanged;
  views.Build(initial.cursor(), all.links(), unchanged);
  EXPECT_FALSE(unchanged.full());
  EXPECT_EQ(unchanged.cursor(), initial.cursor());
  EXPECT_EQ(unchanged.links_size(), 0);
  EXPECT_EQ(unchanged.removed_conn_ids_size(), 0);

  all.mutable_links(1)->clear_last_error();
  Changes status;
  views.Build(initial.cursor(), all.links(), status);
  ASSERT_FALSE(status.full());
  ASSERT_EQ(status.links_size(), 1);
  EXPECT_NE(status.cursor(), initial.cursor());
  EXPECT_EQ(status.links(0).conn_id(), 7u);
  EXPECT_FALSE(status.links(0).has_config());
  EXPECT_TRUE(status.links(0).last_error().empty());

  // 另一客户端仍可从旧基线追到同一状态。
  Changes repeated;
  views.Build(initial.cursor(), all.links(), repeated);
  EXPECT_EQ(repeated.SerializeAsString(), status.SerializeAsString());

  all.mutable_links(0)->mutable_config()->set_conn_name("备用改名");
  all.mutable_links()->RemoveLast();
  auto* added = all.add_links();
  added->set_conn_id(9);
  added->mutable_config()->set_conn_name("新连接");
  Changes next;
  views.Build(status.cursor(), all.links(), next);
  ASSERT_FALSE(next.full());
  ASSERT_EQ(next.links_size(), 2);
  EXPECT_EQ(next.links(0).config().conn_name(), "备用改名");
  EXPECT_EQ(next.links(1).config().conn_name(), "新连接");
  ASSERT_EQ(next.removed_conn_ids_size(), 1);
  EXPECT_EQ(next.removed_conn_ids(0), 7u);

  Changes lost;
  views.Build("失效游标", all.links(), lost);
  ASSERT_TRUE(lost.full());
  EXPECT_EQ(lost.links_size(), 2);
  EXPECT_EQ(lost.cursor(), next.cursor());
  all.clear_links();
  Changes empty;
  views.Build(next.cursor(), all.links(), empty);
  EXPECT_FALSE(empty.full());
  EXPECT_EQ(empty.removed_conn_ids_size(), 2);
  views.Build("", all.links(), empty);
  EXPECT_TRUE(empty.full());
  EXPECT_EQ(empty.links_size(), 0);
  EXPECT_EQ(empty.removed_conn_ids_size(), 0);
}

// 验证四种协议的全量、重排、清除错误、改名、增删、游标重放与空表。
TEST(ProtocolDisplaySync, TracksFourProtocolListsIndependently) {
  CheckListChanges<ListLinksResponse, ListLinkChangesResponse>();
  CheckListChanges<ModbusTCPProto::ListLinksResponse, ModbusTCPProto::ListLinkChangesResponse>();
  CheckListChanges<DLT645Proto::ListLinksResponse, DLT645Proto::ListLinkChangesResponse>();
  CheckListChanges<IEC104Proto::ListLinksResponse, IEC104Proto::ListLinkChangesResponse>();
}

// 验证自动兼容、重连后的标准零值均走状态增量，手动固化兼容会携带完整的配置。
TEST(ProtocolDisplaySync, SeparatesIec104SessionModeFromSavedMode) {
  LinkSnapshots<IEC104Proto::LinkInfo> views;
  IEC104Proto::ListLinksResponse all;
  auto* link = all.add_links();
  link->set_conn_id(7);
  link->mutable_config()->set_conn_name("调度");
  link->mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  auto* status = link->mutable_mode_status();
  status->set_active_mode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  IEC104Proto::ListLinkChangesResponse initial, automatic, counted, reconnected, saved;
  views.Build("", all.links(), initial);
  status->set_active_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  status->set_automatic(true);
  status->set_last_auto_switch_reason("S 帧确认号越界");
  auto* count = status->add_counts();
  count->set_reason(status->last_auto_switch_reason());
  count->set_count(1);
  views.Build(initial.cursor(), all.links(), automatic);
  ASSERT_EQ(automatic.links_size(), 1);
  EXPECT_FALSE(automatic.links(0).has_config());
  EXPECT_TRUE(automatic.links(0).mode_status().automatic());
  count->set_count(2);
  views.Build(automatic.cursor(), all.links(), counted);
  ASSERT_EQ(counted.links_size(), 1);
  EXPECT_FALSE(counted.links(0).has_config());
  ASSERT_EQ(counted.links(0).mode_status().counts_size(), 1);
  EXPECT_EQ(counted.links(0).mode_status().counts(0).count(), 2u);
  status->set_active_mode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  status->set_automatic(false);
  views.Build(counted.cursor(), all.links(), reconnected);
  ASSERT_EQ(reconnected.links_size(), 1);
  EXPECT_FALSE(reconnected.links(0).has_config());
  EXPECT_TRUE(reconnected.links(0).mode_status().has_active_mode());
  EXPECT_FALSE(reconnected.links(0).mode_status().automatic());
  EXPECT_EQ(reconnected.links(0).mode_status().last_auto_switch_reason(), "S 帧确认号越界");
  status->set_active_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  link->mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  views.Build(reconnected.cursor(), all.links(), saved);
  ASSERT_EQ(saved.links_size(), 1);
  EXPECT_EQ(saved.links(0).config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
}

// 验证状态清零不会丢失，连接名不变时，串口配置的变化也会下发整行。
TEST(ProtocolDisplaySync, ClearsStatusAndNoticesNestedConfig) {
  LinkSnapshots<LinkInfo> views;
  ListLinksResponse all;
  auto* link = all.add_links();
  link->set_conn_id(52);
  link->mutable_config()->set_conn_name("采集设备");
  link->set_state(ModbusRTUProto::LINK_STATE_RUNNING);
  link->set_communication_state(ModbusRTUProto::COMMUNICATION_STATE_UNHEALTHY);
  ListLinkChangesResponse initial;
  views.Build("", all.links(), initial);
  link->clear_state();
  link->clear_communication_state();
  ListLinkChangesResponse cleared;
  views.Build(initial.cursor(), all.links(), cleared);
  ASSERT_EQ(cleared.links_size(), 1);
  EXPECT_FALSE(cleared.links(0).has_config());
  EXPECT_EQ(cleared.links(0).communication_state(), ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED);
  EXPECT_EQ(cleared.links(0).state(), ModbusRTUProto::LINK_STATE_UNSPECIFIED);
  link->mutable_config()->mutable_serial()->set_device("/dev/ttyS1");
  ListLinkChangesResponse changed;
  views.Build(cleared.cursor(), all.links(), changed);
  ASSERT_EQ(changed.links_size(), 1);
  EXPECT_EQ(changed.links(0).config().serial().device(), "/dev/ttyS1");
}

// 验证旧快照淘汰、编号冲突及预算不足时客户端能重新取得完整列表。
TEST(ProtocolDisplaySync, EvictsOldEntriesAndFallsBackToFull) {
  LinkSnapshots<LinkInfo> views;
  ListLinksResponse all;
  auto* link = all.add_links();
  link->set_conn_id(10);
  link->mutable_config()->set_conn_name("采集");
  ListLinkChangesResponse initial;
  views.Build("", all.links(), initial);
  ListLinkChangesResponse current;
  for (int i = 0; i < 12; ++i) {
    link->mutable_config()->set_device_id(i + 1);
    views.Build("", all.links(), current);
  }
  views.Build(initial.cursor(), all.links(), current);
  EXPECT_TRUE(current.full());
  ASSERT_EQ(current.links_size(), 1);
  EXPECT_EQ(current.links(0).config().device_id(), 12u);

  LinkSnapshots<LinkInfo> tiny(1);
  tiny.Build("", all.links(), current);
  EXPECT_TRUE(current.full());
  EXPECT_TRUE(current.cursor().empty());
  EXPECT_EQ(current.links_size(), 1);
  *all.add_links() = *link;
  views.Build(initial.cursor(), all.links(), current);
  EXPECT_TRUE(current.full());
  EXPECT_TRUE(current.cursor().empty());
  EXPECT_EQ(current.links_size(), 2);
}

// 验证只有显式支持压缩且达到阈值的读取响应选择 gzip。
TEST(ProtocolDisplaySync, RequiresClientOptInAndLargeResponse) {
  using mskdsp::display::ShouldCompress;
  EXPECT_FALSE(ShouldCompress("", 16384));
  EXPECT_FALSE(ShouldCompress("0", 16384));
  EXPECT_FALSE(ShouldCompress("1", 4095));
  EXPECT_TRUE(ShouldCompress("1", 4096));
  EXPECT_TRUE(ShouldCompress("1", 16384));
  EXPECT_TRUE(ShouldCompress("1", 4 * 1024 * 1024));
  EXPECT_FALSE(ShouldCompress("1", 4 * 1024 * 1024 + 1));
  EXPECT_TRUE(ShouldCompress("1", 8 * 1024 * 1024, mskdsp::display::kModbusTableLimit));
  EXPECT_FALSE(ShouldCompress("1", 64 * 1024 * 1024 + 1, mskdsp::display::kModbusTableLimit));
}
}  // namespace
