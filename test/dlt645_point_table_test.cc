#include <gtest/gtest.h>

#include "DLT645PointTable.h"

namespace {
using DLT645::PointTable;

DLT645Proto::Point MakePoint(const char* tag,
                             const char* di,
                             uint32_t dataLen,
                             DLT645Proto::DataType type,
                             DLT645Proto::AccessMode access) {
  DLT645Proto::Point p;
  p.set_tag(tag);
  p.set_di(di);
  p.set_data_len(dataLen);
  p.set_type(type);
  p.set_access(access);
  p.set_scale(1.0);
  p.set_offset(0.0);
  p.set_deadband(0.0);
  return p;
}

DLT645Proto::BlockItem MakeBlockItem(const char* tag,
                                     uint32_t dataLen,
                                     DLT645Proto::DataType type,
                                     DLT645Proto::AccessMode access) {
  DLT645Proto::BlockItem item;
  item.set_tag(tag);
  item.set_data_len(dataLen);
  item.set_type(type);
  item.set_access(access);
  item.set_scale(1.0);
  item.set_offset(0.0);
  item.set_deadband(0.0);
  return item;
}
}  // 命名空间结束

// 验证：数据块按顺序拼接生成 offset，trim_right_space 默认裁剪且可显式关闭。
TEST(Dlt645PointTableTest, BlockOffsetsAndTrimFlags) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto* block = req.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(5);

  auto item1 = MakeBlockItem("A", 2, DLT645Proto::DATA_TYPE_STRING, DLT645Proto::ACCESS_READ_ONLY);
  *block->add_items() = item1;
  auto item2 = MakeBlockItem("B", 3, DLT645Proto::DATA_TYPE_STRING, DLT645Proto::ACCESS_READ_ONLY);
  item2.set_trim_right_space(false);
  *block->add_items() = item2;

  req.set_replace(true);
  ASSERT_TRUE(table.Upsert(req.points(), req.blocks(), req.replace()).ok());

  const auto& blocks = table.Blocks();
  ASSERT_EQ(blocks.size(), 1u);
  EXPECT_EQ(blocks[0].diText, "040000FF");
  ASSERT_EQ(blocks[0].items.size(), 2u);
  EXPECT_EQ(blocks[0].items[0].offset, 0u);
  EXPECT_EQ(blocks[0].items[1].offset, 2u);
  EXPECT_TRUE(blocks[0].items[0].trimRightSpace);
  EXPECT_FALSE(blocks[0].items[1].trimRightSpace);
}

// 验证：BOOL 点位支持按数据域 byte_index/bit_index 取位，同一 DI 不同 bit 可映射多个遥信。
TEST(Dlt645PointTableTest, AcceptsBoolBitPointsWithSameDi) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto bit0 = MakePoint("DI0", "02010100", 2, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  bit0.set_byte_index(0);
  bit0.set_bit_index(0);
  *req.add_points() = bit0;

  auto bit9 = MakePoint("DI9", "02010100", 2, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  bit9.set_byte_index(1);
  bit9.set_bit_index(1);
  *req.add_points() = bit9;
  req.set_replace(true);

  ASSERT_TRUE(table.Upsert(req.points(), req.blocks(), req.replace()).ok());

  auto stored = table.FindByTag("DI9");
  ASSERT_TRUE(stored.has_value());
  ASSERT_TRUE(stored->byteIndex.has_value());
  ASSERT_TRUE(stored->bitIndex.has_value());
  EXPECT_EQ(stored->byteIndex.value(), 1u);
  EXPECT_EQ(stored->bitIndex.value(), 1u);

  DLT645Proto::PointTable out;
  table.ToProto("conn-bit", &out);
  ASSERT_EQ(out.points_size(), 2);
  EXPECT_TRUE(out.points(0).has_bit_index());
  EXPECT_TRUE(out.points(1).has_bit_index());
}

// 验证：DLT645 BOOL bit 点位拒绝越界 bit、缺少 bit_index 的 byte_index 和同 bit 重复映射。
TEST(Dlt645PointTableTest, RejectsInvalidBoolBitPoints) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest byteWithoutBit;
  auto p1 = MakePoint("A", "02010100", 1, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  p1.set_byte_index(0);
  *byteWithoutBit.add_points() = p1;
  byteWithoutBit.set_replace(true);
  auto st = table.Upsert(byteWithoutBit.points(), byteWithoutBit.blocks(), byteWithoutBit.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  DLT645Proto::UpsertPointTableRequest bitOutOfRange;
  auto p2 = MakePoint("B", "02010100", 1, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  p2.set_bit_index(8);
  *bitOutOfRange.add_points() = p2;
  bitOutOfRange.set_replace(true);
  st = table.Upsert(bitOutOfRange.points(), bitOutOfRange.blocks(), bitOutOfRange.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  DLT645Proto::UpsertPointTableRequest duplicate;
  auto p3 = MakePoint("C", "02010100", 1, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  p3.set_bit_index(0);
  *duplicate.add_points() = p3;
  auto p4 = MakePoint("D", "02010100", 1, DLT645Proto::DATA_TYPE_BOOL, DLT645Proto::ACCESS_READ_ONLY);
  p4.set_bit_index(0);
  *duplicate.add_points() = p4;
  duplicate.set_replace(true);
  st = table.Upsert(duplicate.points(), duplicate.blocks(), duplicate.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：状态字可混合枚举与位遥信，追加和覆盖均拒绝重复条件、长度冲突和整字混用。
TEST(Dlt645PointTableTest, ChecksSharedStatusWordSelectors) {
  using namespace DLT645Proto;
  DLT645::PointTable table;
  auto normal = MakePoint("正常", "02F10005", 2, DATA_TYPE_BOOL, ACCESS_READ_ONLY);
  normal.set_enum_mask(15);
  normal.set_enum_value(0);
  UpsertPointTableRequest initial;
  *initial.add_points() = normal;
  ASSERT_TRUE(table.Upsert(initial.points(), initial.blocks(), true).ok());

  AppendPointTableRequest additions;
  auto off = normal;
  off.set_di("02f10005");
  off.set_tag("关机");
  off.set_enum_value(15);
  *additions.add_points() = off;
  auto exact = normal;
  exact.set_tag("全零");
  exact.set_enum_mask(65535);
  *additions.add_points() = exact;
  auto online = MakePoint("在线", "02F10005", 2, DATA_TYPE_BOOL, ACCESS_READ_ONLY);
  online.set_bit_index(4);
  *additions.add_points() = online;
  ASSERT_TRUE(table.Append(additions.points(), additions.blocks()).ok());

  DLT645Proto::PointTable out;
  table.ToProto("conn-status", &out);
  DLT645::PointTable restored;
  ASSERT_TRUE(restored.Upsert(out.points(), out.blocks(), true).ok());
  ASSERT_EQ(restored.Points().size(), 4u);
  const auto normalPoint = restored.FindByTag("正常");
  ASSERT_TRUE(normalPoint.has_value());
  EXPECT_EQ(normalPoint->enumMask, 15u);
  EXPECT_EQ(normalPoint->enumValue, 0u);
  EXPECT_FALSE(normalPoint->bitIndex.has_value());

  auto duplicate = normal;
  duplicate.set_di("02f10005");
  duplicate.set_tag("重复");
  auto shorter = MakePoint("短数据", "02F10005", 1, DATA_TYPE_BOOL, ACCESS_READ_ONLY);
  shorter.set_bit_index(5);
  auto word = MakePoint("整字", "02F10005", 2, DATA_TYPE_UINT16, ACCESS_READ_ONLY);
  for (const auto& conflict : {duplicate, shorter, word}) {
    SCOPED_TRACE(conflict.tag());
    AppendPointTableRequest batch;
    *batch.add_points() = conflict;
    EXPECT_EQ(restored.Append(batch.points(), batch.blocks()).error_code(), grpc::StatusCode::ALREADY_EXISTS);
    EXPECT_FALSE(restored.FindByTag(conflict.tag()).has_value());
    *batch.add_points() = normal;
    DLT645::PointTable other;
    EXPECT_FALSE(other.Upsert(batch.points(), batch.blocks(), true).ok());
  }
}

// 验证：掩码与比较值成对出现，限两字节只读 BOOL，禁止越界值和位索引混用。
TEST(Dlt645PointTableTest, RejectsInvalidStatusWordSelectors) {
  using namespace DLT645Proto;
  auto valid = MakePoint("状态", "02F10005", 2, DATA_TYPE_BOOL, ACCESS_READ_ONLY);
  valid.set_enum_mask(15);
  valid.set_enum_value(0);
  const auto reject = [&](auto mutate) {
    DLT645::PointTable table;
    AppendPointTableRequest req;
    auto* point = req.add_points();
    *point = valid;
    mutate(*point);
    SCOPED_TRACE(point->ShortDebugString());
    EXPECT_EQ(table.Append(req.points(), req.blocks()).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(table.Upsert(req.points(), req.blocks(), true).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  };
  reject([](auto& p) { p.clear_enum_mask(); });
  reject([](auto& p) { p.clear_enum_value(); });
  reject([](auto& p) { p.set_enum_mask(0); });
  reject([](auto& p) { p.set_enum_mask(65536); });
  reject([](auto& p) { p.set_enum_value(16); });
  reject([](auto& p) { p.set_type(DATA_TYPE_UINT16); });
  reject([](auto& p) { p.set_data_len(1); });
  reject([](auto& p) { p.set_access(ACCESS_READ_WRITE); });
  reject([](auto& p) { p.set_byte_index(0); });
  reject([](auto& p) { p.set_bit_index(0); });
}

// 验证：数据块长度与子项长度之和不一致时拒绝。
TEST(Dlt645PointTableTest, RejectsBlockLengthMismatch) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto* block = req.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(4);
  *block->add_items() = MakeBlockItem("A", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);
  *block->add_items() = MakeBlockItem("B", 3, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);
  req.set_replace(true);

  auto st = table.Upsert(req.points(), req.blocks(), req.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：同一 tag 不允许在多个数据块中重复定义。
TEST(Dlt645PointTableTest, RejectsDuplicateTagAcrossBlocks) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto* block1 = req.add_blocks();
  block1->set_block_di("040000FF");
  block1->set_block_data_len(2);
  *block1->add_items() = MakeBlockItem("A", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);

  auto* block2 = req.add_blocks();
  block2->set_block_di("040001FF");
  block2->set_block_data_len(2);
  *block2->add_items() = MakeBlockItem("A", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);
  req.set_replace(true);

  auto st = table.Upsert(req.points(), req.blocks(), req.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：数据块与单点定义不一致时拒绝。
TEST(Dlt645PointTableTest, RejectsMismatchBetweenPointAndBlock) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  *req.add_points() = MakePoint("A", "02010100", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_WRITE);

  auto* block = req.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(3);
  *block->add_items() = MakeBlockItem("A", 3, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);
  req.set_replace(true);

  auto st = table.Upsert(req.points(), req.blocks(), req.replace());
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：读块写点允许共存（定义一致时可通过）。
TEST(Dlt645PointTableTest, AllowsReadBlockWritePointWithSameDefinition) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  *req.add_points() = MakePoint("A", "02010100", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_WRITE);

  auto* block = req.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(2);
  *block->add_items() = MakeBlockItem("A", 2, DLT645Proto::DATA_TYPE_UINT16, DLT645Proto::ACCESS_READ_ONLY);
  req.set_replace(true);

  ASSERT_TRUE(table.Upsert(req.points(), req.blocks(), req.replace()).ok());
  EXPECT_TRUE(table.FindByTag("A").has_value());
  EXPECT_TRUE(table.BlockTags().find("A") != table.BlockTags().end());
  EXPECT_TRUE(table.ReadGroups().empty());
}

// 验证：追加比较 DI 时忽略十六进制字母大小写，保留已有数据，且同一 DI 可追加不同位。
TEST(Dlt645PointTableTest, AppendRejectsAddressAndTagConflictsWithoutChangingTable) {
  using namespace DLT645Proto;
  DLT645::PointTable table;
  UpsertPointTableRequest existing;
  auto bit = MakePoint("原位点", "02ab0000", 2, DATA_TYPE_BOOL, ACCESS_READ_ONLY);
  bit.set_bit_index(0);
  *existing.add_points() = bit;
  auto *existingBlock = existing.add_blocks();
  existingBlock->set_block_di("04ab00ff");
  existingBlock->set_block_data_len(2);
  *existingBlock->add_items() = MakeBlockItem("原块子项", 2, DATA_TYPE_UINT16, ACCESS_READ_ONLY);
  ASSERT_TRUE(table.Upsert(existing.points(), existing.blocks(), true).ok());

  AppendPointTableRequest additions;
  bit.set_tag("新位点");
  bit.set_di("02AB0000");
  bit.set_bit_index(1);
  *additions.add_points() = bit;
  auto *candidate = additions.add_points();
  *candidate = bit;
  candidate->set_tag("冲突位点");
  candidate->set_bit_index(0);
  EXPECT_EQ(table.Append(additions.points(), additions.blocks()).error_code(),
            grpc::StatusCode::ALREADY_EXISTS);
  EXPECT_FALSE(table.FindByTag("新位点").has_value());

  additions.mutable_points()->RemoveLast();
  auto *block = additions.add_blocks();
  block->set_block_di("04AB00FF");
  block->set_block_data_len(2);
  *block->add_items() = MakeBlockItem("新块子项", 2, DATA_TYPE_UINT16, ACCESS_READ_ONLY);
  EXPECT_EQ(table.Append(additions.points(), additions.blocks()).error_code(),
            grpc::StatusCode::ALREADY_EXISTS);
  block->set_block_di("040000FF");
  block->mutable_items(0)->set_tag("原位点");
  EXPECT_EQ(table.Append(additions.points(), additions.blocks()).error_code(),
            grpc::StatusCode::ALREADY_EXISTS);
  EXPECT_FALSE(table.FindByTag("新位点").has_value());

  block->mutable_items(0)->set_tag("新块子项");
  ASSERT_TRUE(table.Append(additions.points(), additions.blocks()).ok());
  ASSERT_EQ(table.Blocks().size(), 2u);
  EXPECT_EQ(table.Blocks().front().diText, "04ab00ff");
  const auto old = table.FindByTag("原位点");
  ASSERT_TRUE(old.has_value());
  EXPECT_EQ(old->diText, "02ab0000");
  EXPECT_EQ(table.Append(additions.points(), additions.blocks()).error_code(),
            grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：单点与数据块子项优先使用十进制文本，并以固定 20 位小数回显。
TEST(Dlt645PointTableTest, DecimalEngineeringFieldsTakePriorityAndRoundTrip) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto point = MakePoint("P", "02010100", 2, DLT645Proto::DATA_TYPE_UINT16,
                         DLT645Proto::ACCESS_READ_ONLY);
  point.set_scale(99.0);
  point.set_offset(99.0);
  point.set_deadband(99.0);
  point.set_scale_decimal("1e-20");
  point.set_offset_decimal("-0.25000000000000000000");
  point.set_deadband_decimal("0.123456789012345678905");
  *req.add_points() = point;

  auto *block = req.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(2);
  auto item = MakeBlockItem("B", 2, DLT645Proto::DATA_TYPE_UINT16,
                            DLT645Proto::ACCESS_READ_ONLY);
  item.set_scale_decimal("2.5e-1");
  item.set_offset_decimal("0.1");
  item.set_deadband_decimal("0.2");
  *block->add_items() = item;
  req.set_replace(true);

  ASSERT_TRUE(table.Upsert(req.points(), req.blocks(), req.replace()).ok());
  const auto stored = table.FindByTag("P");
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->scale.ToFixedString(), "0.00000000000000000001");
  EXPECT_EQ(stored->offset.ToFixedString(), "-0.25000000000000000000");
  EXPECT_EQ(stored->deadband.ToFixedString(), "0.12345678901234567891");

  const auto &blocks = table.Blocks();
  ASSERT_EQ(blocks.size(), 1u);
  ASSERT_EQ(blocks.front().items.size(), 1u);
  EXPECT_EQ(blocks.front().items.front().point.scale.ToFixedString(),
            "0.25000000000000000000");

  DLT645Proto::PointTable out;
  table.ToProto("conn-decimal", &out);
  ASSERT_EQ(out.points_size(), 1);
  EXPECT_EQ(out.points(0).scale_decimal(), "0.00000000000000000001");
  EXPECT_EQ(out.points(0).offset_decimal(), "-0.25000000000000000000");
  EXPECT_EQ(out.points(0).deadband_decimal(), "0.12345678901234567891");
  ASSERT_EQ(out.blocks_size(), 1);
  ASSERT_EQ(out.blocks(0).items_size(), 1);
  EXPECT_EQ(out.blocks(0).items(0).scale_decimal(),
            "0.25000000000000000000");
}

// 验证：十进制文本非法时不回退旧 double。
TEST(Dlt645PointTableTest, RejectsInvalidDecimalEngineeringFields) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest invalidPoint;
  auto point = MakePoint("P", "02010100", 2, DLT645Proto::DATA_TYPE_UINT16,
                         DLT645Proto::ACCESS_READ_ONLY);
  point.set_scale_decimal("0.1x");
  *invalidPoint.add_points() = point;
  invalidPoint.set_replace(true);
  auto status = table.Upsert(invalidPoint.points(), invalidPoint.blocks(),
                             invalidPoint.replace());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_NE(status.error_message().find("scale_decimal"), std::string::npos);

}

// 验证：负死区允许配置，并按小于等于零时不过滤的兼容语义原样保存。
TEST(Dlt645PointTableTest, AcceptsNegativeDeadbandAsDisabledFilter) {
  PointTable table;
  DLT645Proto::UpsertPointTableRequest negativeBlockDeadband;
  auto *block = negativeBlockDeadband.add_blocks();
  block->set_block_di("040000FF");
  block->set_block_data_len(2);
  auto item = MakeBlockItem("B", 2, DLT645Proto::DATA_TYPE_UINT16,
                            DLT645Proto::ACCESS_READ_ONLY);
  item.set_deadband_decimal("-1e-20");
  *block->add_items() = item;
  negativeBlockDeadband.set_replace(true);
  const auto status = table.Upsert(negativeBlockDeadband.points(),
                                   negativeBlockDeadband.blocks(),
                                   negativeBlockDeadband.replace());
  ASSERT_TRUE(status.ok());
  ASSERT_EQ(table.Blocks().size(), 1u);
  ASSERT_EQ(table.Blocks().front().items.size(), 1u);
  EXPECT_EQ(table.Blocks().front().items.front().point.deadband.ToFixedString(),
            "-0.00000000000000000001");
}

// 验证：未提供十进制文本的旧 double 点表仍可加载，并按可见十进制语义进入 Decimal20。
TEST(Dlt645PointTableTest, LegacyDoubleEngineeringFieldsRemainCompatible) {
  PointTable table;

  DLT645Proto::UpsertPointTableRequest req;
  auto point = MakePoint("P", "02010100", 2, DLT645Proto::DATA_TYPE_UINT16,
                         DLT645Proto::ACCESS_READ_ONLY);
  point.set_scale(0.1);
  point.set_offset(0.2);
  point.set_deadband(0.3);
  *req.add_points() = point;
  req.set_replace(true);

  ASSERT_TRUE(table.Upsert(req.points(), req.blocks(), req.replace()).ok());
  const auto stored = table.FindByTag("P");
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->scale.ToFixedString(), "0.10000000000000000000");
  EXPECT_EQ(stored->offset.ToFixedString(), "0.20000000000000000000");
  EXPECT_EQ(stored->deadband.ToFixedString(), "0.30000000000000000000");
}
