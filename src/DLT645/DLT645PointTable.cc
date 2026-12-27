#include "DLT645PointTable.h"

#include <algorithm>
#include <format>
#include <iomanip>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "Logger.h"

namespace {
bool isHexChar(char ch) {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

uint8_t hexValue(char ch) {
  if (ch >= '0' && ch <= '9') {
    return static_cast<uint8_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<uint8_t>(ch - 'a' + 10);
  }
  return static_cast<uint8_t>(ch - 'A' + 10);
}

bool requireDataLen(uint32_t dataLen, uint32_t expected) {
  return dataLen == expected;
}

bool isBitBool(const DLT645Proto::Point& point) {
  return point.type() == DLT645Proto::DATA_TYPE_BOOL && point.has_bit_index();
}

bool isBitBool(const DLT645Proto::BlockItem& item) {
  return item.type() == DLT645Proto::DATA_TYPE_BOOL && item.has_bit_index();
}

bool validateBitPosition(uint32_t dataLen, uint32_t byteIndex, uint32_t bitIndex) {
  return byteIndex < dataLen && bitIndex < 8;
}

std::string normalizeDi(std::string di) {
  for (auto& ch : di) {
    if (ch >= 'a' && ch <= 'f') {
      ch = static_cast<char>(ch - 'a' + 'A');
    }
  }
  return di;
}

struct DiPoint {
  uint32_t dataLen;
  uint32_t byteIndex;
  std::optional<uint32_t> bitIndex;
  std::optional<uint32_t> enumMask;
  std::optional<uint32_t> enumValue;

  explicit DiPoint(const DLT645::PointTable::Point& point)
      : dataLen(point.dataLen), byteIndex(point.byteIndex.value_or(0)),
        bitIndex(point.type == DLT645Proto::DATA_TYPE_BOOL ? point.bitIndex : std::nullopt),
        enumMask(point.enumMask), enumValue(point.enumValue) {}

  explicit DiPoint(const DLT645Proto::Point& point)
      : dataLen(point.data_len()), byteIndex(point.byte_index()) {
    if (isBitBool(point)) {
      bitIndex = point.bit_index();
    }
    if (point.has_enum_mask()) {
      enumMask = point.enum_mask();
      enumValue = point.enum_value();
    }
  }

  bool conflictsWith(const DiPoint& other) const {
    if ((!bitIndex && !enumMask) || (!other.bitIndex && !other.enumMask)) {
      return true;
    }
    if (enumMask || other.enumMask) {
      return enumMask == other.enumMask && enumValue == other.enumValue;
    }
    return byteIndex == other.byteIndex && bitIndex == other.bitIndex;
  }
};

template <typename Point>
bool hasValidAppendType(const Point& point) {
  return DLT645Proto::DataType_IsValid(point.type()) &&
      DLT645Proto::AccessMode_IsValid(point.access()) &&
      (point.type() == DLT645Proto::DATA_TYPE_BOOL ||
       (!point.has_byte_index() && !point.has_bit_index()));
}

std::expected<mskdsp::numeric::Decimal20, mskdsp::numeric::DecimalError>
pointDecimal(std::string_view decimalText, double legacyValue) {
  return mskdsp::numeric::ParseConfiguredDecimal(decimalText, legacyValue);
}

grpc::Status validateDecimalField(std::string_view fieldName,
                                  std::string_view decimalText,
                                  double legacyValue) {
  const auto value = pointDecimal(decimalText, legacyValue);
  if (value.has_value()) {
    return grpc::Status::OK;
  }
  return grpc::Status(
      grpc::StatusCode::INVALID_ARGUMENT,
      std::format("{} 的十进制配置非法: {}", fieldName,
                  mskdsp::numeric::DecimalErrorMessage(value.error())));
}

std::string formatHex(const std::array<uint8_t, 4>& data) {
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (uint8_t b : data) {
    oss << std::setw(2) << static_cast<int>(b);
  }
  return oss.str();
}
}  // namespace

namespace DLT645 {

grpc::Status PointTable::Upsert(const google::protobuf::RepeatedPtrField<DLT645Proto::Point>& points,
                                const google::protobuf::RepeatedPtrField<DLT645Proto::Block>& blocks,
                                bool replace) {
  pointIndex_.Reset();
  blockIndex_.Reset();
  if (replace) {
    byTag_.clear();
    tagsByDi_.clear();
    blocks_.clear();
    blockDiSet_.clear();
    blockItemByTag_.clear();
    blockTags_.clear();
  }

  for (const auto& point : points) {
    auto status = validatePoint(point);
    if (!status.ok()) {
      return status;
    }
  }
  for (const auto& block : blocks) {
    auto status = validateBlock(block);
    if (!status.ok()) {
      return status;
    }
  }

  for (const auto& point : points) {
    auto status = insertOrUpdatePoint(point);
    if (!status.ok()) {
      return status;
    }
  }
  for (const auto& block : blocks) {
    auto status = insertOrUpdateBlock(block);
    if (!status.ok()) {
      return status;
    }
  }
  std::size_t order = 0;
  for (auto& [_, point] : byTag_) point.tableOrder = order++;
  return grpc::Status::OK;
}

grpc::Status PointTable::Append(
    const google::protobuf::RepeatedPtrField<DLT645Proto::Point>& points,
    const google::protobuf::RepeatedPtrField<DLT645Proto::Block>& blocks) {
  if (points.empty() && blocks.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "没有要追加的单点或数据块");
  }

  std::unordered_set<std::string> tags = blockTags_;
  std::unordered_map<std::string, std::vector<DiPoint>> pointsByDi;
  for (const auto& [tag, point] : byTag_) {
    tags.insert(tag);
    pointsByDi[normalizeDi(point.diText)].emplace_back(point);
  }
  std::unordered_set<std::string> blockDis;
  for (const auto& block : blocks_) {
    blockDis.insert(normalizeDi(block.diText));
  }

  for (const auto& point : points) {
    if (!hasValidAppendType(point)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "单点类型、访问属性或位索引非法");
    }
    if (!tags.insert(point.tag()).second) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "点位标签已存在: " + point.tag());
    }
    auto di = normalizeDi(point.di());
    if (blockDis.contains(di)) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "单点 DI 已被数据块使用: " + di);
    }
    const DiPoint candidate(point);
    auto& existingPoints = pointsByDi[di];
    for (const auto& existing : existingPoints) {
      if (candidate.conflictsWith(existing)) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "单点 DI、位位置或枚举条件已存在: " + di);
      }
      if (candidate.dataLen != existing.dataLen) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "同 DI 遥信的字节数冲突: " + di);
      }
    }
    existingPoints.push_back(candidate);
  }

  for (const auto& block : blocks) {
    auto di = normalizeDi(block.block_di());
    if (pointsByDi.contains(di) || !blockDis.insert(di).second) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "数据块 DI 或同地址单点已存在: " + di);
    }
    for (const auto& item : block.items()) {
      if (!hasValidAppendType(item) || item.access() != DLT645Proto::ACCESS_READ_ONLY) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块子项类型、访问属性或位索引非法");
      }
      if (!tags.insert(item.tag()).second) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "数据块子项标签已存在: " + item.tag());
      }
    }
  }

  return Upsert(points, blocks, false);
}

std::optional<PointTable::Point> PointTable::FindByTag(const std::string& tag) const {
  auto it = byTag_.find(tag);
  if (it == byTag_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::vector<PointTable::Point> PointTable::Points() const {
  std::vector<Point> points;
  points.reserve(byTag_.size());
  for (const auto& item : byTag_) {
    points.push_back(item.second);
  }
  std::sort(points.begin(), points.end(),
            [](const Point& lhs, const Point& rhs) { return lhs.tag < rhs.tag; });
  return points;
}

std::vector<std::vector<PointTable::Point>> PointTable::ReadGroups() const {
  // 沿用首个可读标签的轮询顺序，同一 DI 的其他遥信共享本次应答。
  std::vector<std::vector<Point>> groups;
  std::unordered_map<std::string, size_t> groupByDi;
  for (auto& point : Points()) {
    if (point.access == DLT645Proto::ACCESS_WRITE_ONLY || blockTags_.contains(point.tag)) {
      continue;
    }
    const auto [it, inserted] = groupByDi.try_emplace(normalizeDi(point.diText), groups.size());
    if (inserted) {
      groups.emplace_back();
    }
    groups[it->second].push_back(std::move(point));
  }
  return groups;
}

const std::vector<PointTable::Block>& PointTable::Blocks() const {
  return blocks_;
}

std::vector<std::string> PointTable::Tags() const {
  std::unordered_set<std::string> unique;
  unique.reserve(byTag_.size() + blockTags_.size());
  for (const auto& item : byTag_) {
    unique.insert(item.first);
  }
  for (const auto& tag : blockTags_) {
    unique.insert(tag);
  }
  std::vector<std::string> tags;
  tags.reserve(unique.size());
  for (const auto& tag : unique) {
    tags.push_back(tag);
  }
  std::sort(tags.begin(), tags.end());
  return tags;
}

const std::unordered_set<std::string>& PointTable::BlockTags() const {
  return blockTags_;
}

namespace {
template <typename Output>
void writePointFields(const PointTable::Point& point, Output* outPoint) {
  outPoint->set_tag(point.tag);
  outPoint->set_data_len(point.dataLen);
  outPoint->set_type(point.type);
  outPoint->set_access(point.access);
  const auto legacyScale = point.scale.ToDouble();
  const auto legacyOffset = point.offset.ToDouble();
  const auto legacyDeadband = point.deadband.ToDouble();
  if (legacyScale.has_value()) {
    outPoint->set_scale(*legacyScale);
  }
  if (legacyOffset.has_value()) {
    outPoint->set_offset(*legacyOffset);
  }
  if (legacyDeadband.has_value()) {
    outPoint->set_deadband(*legacyDeadband);
  }
  outPoint->set_scale_decimal(point.scale.ToFixedString());
  outPoint->set_offset_decimal(point.offset.ToFixedString());
  outPoint->set_deadband_decimal(point.deadband.ToFixedString());
  if (point.byteIndex.has_value()) {
    outPoint->set_byte_index(point.byteIndex.value());
  }
  if (point.bitIndex.has_value()) {
    outPoint->set_bit_index(point.bitIndex.value());
  }
}

void writePoint(const PointTable::Point& point, DLT645Proto::Point* outPoint) {
  writePointFields(point, outPoint);
  outPoint->set_di(point.diText);
  if (point.enumMask.has_value()) {
    outPoint->set_enum_mask(point.enumMask.value());
    outPoint->set_enum_value(point.enumValue.value());
  }
}

void writeBlock(const PointTable::Block& block, DLT645Proto::Block* outBlock) {
  outBlock->set_block_di(block.diText);
  outBlock->set_block_data_len(block.dataLen);
  for (const auto& item : block.items) {
    auto* outItem = outBlock->add_items();
    writePointFields(item.point, outItem);
    outItem->set_trim_right_space(item.trimRightSpace);
  }
}
}  // namespace

void PointTable::ToProto(const std::string& connName, DLT645Proto::PointTable* out) const {
  if (!out) return;
  out->Clear();
  out->set_conn_name(connName);
  for (const auto& item : byTag_) writePoint(item.second, out->add_points());
  for (const auto& block : blocks_) writeBlock(block, out->add_blocks());
}

grpc::Status PointTable::ReadPage(const DLT645Proto::PointPageQuery& query, DLT645Proto::PointTable* out) const {
  if ((query.has_data_type() && !DLT645Proto::DataType_IsValid(query.data_type())) ||
      (query.has_access() && !DLT645Proto::AccessMode_IsValid(query.access()))) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "DLT645 点表筛选类型无效"};
  }
  const auto search = mskdsp::display::PointSearchText(query.search());
  const auto di = mskdsp::display::PointSearchText(query.di());
  auto matches = [&](const Point& point) {
    return (!query.has_data_type() || point.type == query.data_type()) &&
           (!query.has_access() || point.access == query.access()) &&
           mskdsp::display::PointTextContains(point.tag, search);
  };
  auto* info = out->mutable_page();
  info->set_point_count(byTag_.size());
  info->set_block_count(blocks_.size());
  const bool ascending = query.sort() == "ascend";
  if (query.blocks()) {
    auto blockMatches = [&](const Block& block) {
      if (!mskdsp::display::PointTextContains(block.diText, di)) return false;
      if (search.empty() && !query.has_data_type() && !query.has_access()) return true;
      return std::any_of(block.items.begin(), block.items.end(),
          [&](const BlockItem& item) { return matches(item.point); });
    };
    auto before = [&](const Block& a, const Block& b) {
      if (query.sort().empty()) return &a < &b;  // 同一 blocks_ 数组内沿用配置次序。
      return ascending ? a.diText < b.diText : a.diText > b.diText;
    };
    auto emit = [&](const Block& block) { writeBlock(block, out->add_blocks()); };
    if (query.has_selection()) {
      auto lookup = [&](const std::string& tag) -> const Block* {
        const auto it = blockItemByTag_.find(tag);
        if (it == blockItemByTag_.end()) return nullptr;
        const auto& block = blocks_[it->second.block];
        if (!mskdsp::display::PointTextContains(block.diText, di)) return nullptr;
        return matches(block.items[it->second.item].point) ? &block : nullptr;
      };
      return blockIndex_.ReadSelection(query, blocks_.size(), lookup, before, emit, info);
    }
    return blockIndex_.Read(query, blocks_, std::identity{}, blockMatches, before, emit, info, query.sort().empty());
  }
  auto before = [&](const Point& a, const Point& b) {
    if (query.sort().empty()) return a.tableOrder < b.tableOrder;
    if (a.diText == b.diText) return a.tag < b.tag;
    return ascending ? a.diText < b.diText : a.diText > b.diText;
  };
  return pointIndex_.ReadPoints(query, byTag_,
      [&](const Point& point) { return mskdsp::display::PointTextContains(point.diText, di) && matches(point); },
      before, [&](const Point& point) { writePoint(point, out->add_points()); }, info, query.sort().empty());
}

bool PointTable::isSameDefinition(const Point& lhs, const Point& rhs) {
  return lhs.dataLen == rhs.dataLen &&
      lhs.type == rhs.type &&
      lhs.scale == rhs.scale &&
      lhs.offset == rhs.offset &&
      lhs.deadband == rhs.deadband &&
      lhs.byteIndex == rhs.byteIndex &&
      lhs.bitIndex == rhs.bitIndex &&
      lhs.enumMask == rhs.enumMask &&
      lhs.enumValue == rhs.enumValue;
}

grpc::Status PointTable::validatePoint(const DLT645Proto::Point& point) {
  if (point.tag().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tag 不能为空");
  }
  if (point.di().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 不能为空");
  }
  if (point.di().size() != 8) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 必须为 8 位十六进制字符串");
  }
  for (char ch : point.di()) {
    if (!isHexChar(ch)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 必须为十六进制字符串");
    }
  }
  if (point.data_len() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "data_len 不能为空");
  }
  if (point.type() == DLT645Proto::DATA_TYPE_UNSPECIFIED) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "type 不能为空");
  }
  if (point.access() == DLT645Proto::ACCESS_UNSPECIFIED) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "access 不能为空");
  }
  auto decimalStatus = validateDecimalField(
      "scale_decimal", point.scale_decimal(), point.scale());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  decimalStatus = validateDecimalField(
      "offset_decimal", point.offset_decimal(), point.offset());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  decimalStatus = validateDecimalField(
      "deadband_decimal", point.deadband_decimal(), point.deadband());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  if (point.has_enum_mask() || point.has_enum_value()) {
    if (point.type() != DLT645Proto::DATA_TYPE_BOOL ||
        point.access() != DLT645Proto::ACCESS_READ_ONLY || point.data_len() != 2) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "枚举遥信仅支持两字节只读 BOOL 单点");
    }
    if (point.has_byte_index() || point.has_bit_index()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "枚举遥信不能同时配置字节或位索引");
    }
    if (!point.has_enum_mask() || !point.has_enum_value() || point.enum_mask() == 0 ||
        point.enum_mask() > 0xFFFFu || (point.enum_value() & ~point.enum_mask()) != 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "枚举遥信必须同时配置掩码和匹配值，掩码为 1 至 65535，匹配值不能包含掩码外的位");
    }
  } else if (isBitBool(point)) {
    const uint32_t byteIndex = point.has_byte_index() ? point.byte_index() : 0;
    if (!validateBitPosition(point.data_len(), byteIndex, point.bit_index())) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "BOOL 点位 bit 位置超出 data_len 范围");
    }
    if (point.access() != DLT645Proto::ACCESS_READ_ONLY) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "BOOL bit 点位仅支持只读遥信");
    }
  } else if (point.type() == DLT645Proto::DATA_TYPE_BOOL && point.has_byte_index()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "byte_index 需要和 bit_index 同时配置");
  } else if (point.type() == DLT645Proto::DATA_TYPE_BOOL && !requireDataLen(point.data_len(), 1)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "BOOL 点位 data_len 必须为 1");
  }
  if (point.type() == DLT645Proto::DATA_TYPE_UINT16 && !requireDataLen(point.data_len(), 2)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "UINT16 点位 data_len 必须为 2");
  }
  if (point.type() == DLT645Proto::DATA_TYPE_UINT32 && !requireDataLen(point.data_len(), 4)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "UINT32 点位 data_len 必须为 4");
  }
  if (point.type() == DLT645Proto::DATA_TYPE_FLOAT && !requireDataLen(point.data_len(), 4)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "FLOAT 点位 data_len 必须为 4");
  }
  return grpc::Status::OK;
}

grpc::Status PointTable::validateBlockItem(const DLT645Proto::BlockItem& item) {
  if (item.tag().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块子项 tag 不能为空");
  }
  if (item.data_len() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块子项 data_len 不能为空");
  }
  if (item.type() == DLT645Proto::DATA_TYPE_UNSPECIFIED) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块子项 type 不能为空");
  }
  if (item.access() == DLT645Proto::ACCESS_UNSPECIFIED) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块子项 access 不能为空");
  }
  auto decimalStatus = validateDecimalField(
      "数据块子项 scale_decimal", item.scale_decimal(), item.scale());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  decimalStatus = validateDecimalField(
      "数据块子项 offset_decimal", item.offset_decimal(), item.offset());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  decimalStatus = validateDecimalField(
      "数据块子项 deadband_decimal", item.deadband_decimal(), item.deadband());
  if (!decimalStatus.ok()) {
    return decimalStatus;
  }
  if (isBitBool(item)) {
    const uint32_t byteIndex = item.has_byte_index() ? item.byte_index() : 0;
    if (!validateBitPosition(item.data_len(), byteIndex, item.bit_index())) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 BOOL 子项 bit 位置超出 data_len 范围");
    }
    if (item.access() != DLT645Proto::ACCESS_READ_ONLY) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 BOOL bit 子项仅支持只读遥信");
    }
  } else if (item.type() == DLT645Proto::DATA_TYPE_BOOL && item.has_byte_index()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 BOOL 子项 byte_index 需要和 bit_index 同时配置");
  } else if (item.type() == DLT645Proto::DATA_TYPE_BOOL && !requireDataLen(item.data_len(), 1)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 BOOL 子项 data_len 必须为 1");
  }
  if (item.type() == DLT645Proto::DATA_TYPE_UINT16 && !requireDataLen(item.data_len(), 2)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 UINT16 子项 data_len 必须为 2");
  }
  if (item.type() == DLT645Proto::DATA_TYPE_UINT32 && !requireDataLen(item.data_len(), 4)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 UINT32 子项 data_len 必须为 4");
  }
  if (item.type() == DLT645Proto::DATA_TYPE_FLOAT && !requireDataLen(item.data_len(), 4)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 FLOAT 子项 data_len 必须为 4");
  }
  return grpc::Status::OK;
}

grpc::Status PointTable::validateBlock(const DLT645Proto::Block& block) {
  if (block.block_di().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "block_di 不能为空");
  }
  if (block.block_di().size() != 8) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "block_di 必须为 8 位十六进制字符串");
  }
  for (char ch : block.block_di()) {
    if (!isHexChar(ch)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "block_di 必须为十六进制字符串");
    }
  }
  if (block.block_data_len() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "block_data_len 不能为空");
  }
  if (block.items_size() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块 items 不能为空");
  }
  uint64_t totalLen = 0;
  for (const auto& item : block.items()) {
    auto status = validateBlockItem(item);
    if (!status.ok()) {
      return status;
    }
    totalLen += item.data_len();
  }
  if (totalLen != block.block_data_len()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块长度与子项长度之和不一致");
  }
  return grpc::Status::OK;
}

bool PointTable::parseHexByte(std::string_view text, uint8_t* out) {
  if (out == nullptr || text.size() != 2) {
    return false;
  }
  if (!isHexChar(text[0]) || !isHexChar(text[1])) {
    return false;
  }
  *out = static_cast<uint8_t>((hexValue(text[0]) << 4) | hexValue(text[1]));
  return true;
}

grpc::Status PointTable::parseDi(const std::string& di, std::array<uint8_t, 4>* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 解析失败");
  }
  if (di.size() != 8) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 必须为 8 位十六进制字符串");
  }
  for (size_t i = 0; i < 4; ++i) {
    uint8_t value = 0;
    if (!parseHexByte(std::string_view(di).substr(i * 2, 2), &value)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "di 包含非法十六进制字符");
    }
    (*out)[i] = value;
  }
  std::reverse(out->begin(), out->end());
  return grpc::Status::OK;
}

grpc::Status PointTable::insertOrUpdatePoint(const DLT645Proto::Point& point) {
  std::array<uint8_t, 4> di{};
  auto status = parseDi(point.di(), &di);
  if (!status.ok()) {
    return status;
  }

  auto existingTag = byTag_.find(point.tag());
  if (existingTag != byTag_.end()) {
    if (existingTag->second.diBytes != di) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "tag 已映射到其他 di");
    }
  }
  const auto normalizedDi = normalizeDi(point.di());
  auto existingDi = tagsByDi_.find(normalizedDi);
  if (existingDi != tagsByDi_.end()) {
    const DiPoint candidate(point);
    for (const auto& tag : existingDi->second) {
      if (tag == point.tag()) {
        continue;
      }
      auto tagIt = byTag_.find(tag);
      if (tagIt == byTag_.end()) {
        continue;
      }
      const auto& existingPoint = tagIt->second;
      if (candidate.conflictsWith(DiPoint(existingPoint))) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "同一 DI 不能重复映射整字、相同位或相同枚举条件");
      }
      if (existingPoint.dataLen != point.data_len()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "同 DI 遥信 data_len 必须一致");
      }
    }
  }

  Point p;
  p.tag = point.tag();
  p.diText = point.di();
  p.diBytes = di;
  p.dataLen = point.data_len();
  p.type = point.type();
  p.access = point.access();
  p.scale = pointDecimal(point.scale_decimal(), point.scale()).value();
  if (p.scale.IsZero()) {
    p.scale = mskdsp::numeric::Decimal20::FromInt64(1).value();
  }
  p.offset = pointDecimal(point.offset_decimal(), point.offset()).value();
  p.deadband =
      pointDecimal(point.deadband_decimal(), point.deadband()).value();
  if (p.type != DLT645Proto::DATA_TYPE_BOOL &&
      (point.scale_decimal().empty() || point.offset_decimal().empty() ||
       point.deadband_decimal().empty())) {
    LOG_WARNING("DLT645 点位使用旧 double 工程量配置兼容解析: tag={}",
                p.tag);
  }
  if (point.has_bit_index()) {
    p.byteIndex = point.has_byte_index() ? point.byte_index() : 0;
    p.bitIndex = point.bit_index();
  }
  if (point.has_enum_mask()) {
    p.enumMask = point.enum_mask();
    p.enumValue = point.enum_value();
  }

  auto blockIt = blockItemByTag_.find(p.tag);
  if (blockIt != blockItemByTag_.end()) {
    const auto& position = blockIt->second;
    if (!isSameDefinition(blocks_[position.block].items[position.item].point, p)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块与单点定义不一致");
    }
    LOG_WARNING("DLT645 点表存在读块写点冲突: tag={}, 读使用数据块, 写使用单点", p.tag);
  }

  byTag_[p.tag] = p;
  auto& tags = tagsByDi_[normalizedDi];
  if (std::find(tags.begin(), tags.end(), p.tag) == tags.end()) {
    tags.push_back(p.tag);
  }
  LOG_DEBUG("DLT645 点表写入点位: tag={}, 配置DI={}, 发送DI={}, data_len={}, byte_index={}, bit_index={}, enum_mask={}, enum_value={}, scale={}, offset={}, deadband={}",
            p.tag,
            p.diText,
            formatHex(p.diBytes),
            p.dataLen,
            p.byteIndex.has_value() ? std::to_string(p.byteIndex.value()) : "-",
            p.bitIndex.has_value() ? std::to_string(p.bitIndex.value()) : "-",
            p.enumMask.has_value() ? std::to_string(p.enumMask.value()) : "-",
            p.enumValue.has_value() ? std::to_string(p.enumValue.value()) : "-",
            p.scale.ToString(),
            p.offset.ToString(),
            p.deadband.ToString());
  return grpc::Status::OK;
}

grpc::Status PointTable::insertOrUpdateBlock(const DLT645Proto::Block& block) {
  if (blockDiSet_.find(block.block_di()) != blockDiSet_.end()) {
    return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "block_di 已存在");
  }

  std::array<uint8_t, 4> di{};
  auto status = parseDi(block.block_di(), &di);
  if (!status.ok()) {
    return status;
  }

  Block blockDef;
  blockDef.diText = block.block_di();
  blockDef.diBytes = di;
  blockDef.dataLen = block.block_data_len();
  blockDef.items.reserve(block.items_size());

  std::unordered_set<std::string> localTags;
  localTags.reserve(static_cast<size_t>(block.items_size()));

  uint32_t offset = 0;
  for (const auto& item : block.items()) {
    if (localTags.find(item.tag()) != localTags.end()) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "数据块内 tag 重复");
    }
    if (blockItemByTag_.find(item.tag()) != blockItemByTag_.end()) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "tag 已在其他数据块中定义");
    }
    localTags.insert(item.tag());

    Point p;
    p.tag = item.tag();
    p.dataLen = item.data_len();
    p.type = item.type();
    p.access = item.access();
    p.scale = pointDecimal(item.scale_decimal(), item.scale()).value();
    if (p.scale.IsZero()) {
      p.scale = mskdsp::numeric::Decimal20::FromInt64(1).value();
    }
    p.offset = pointDecimal(item.offset_decimal(), item.offset()).value();
    p.deadband =
        pointDecimal(item.deadband_decimal(), item.deadband()).value();
    if (p.type != DLT645Proto::DATA_TYPE_BOOL &&
        (item.scale_decimal().empty() || item.offset_decimal().empty() ||
         item.deadband_decimal().empty())) {
      LOG_WARNING("DLT645 数据块子项使用旧 double 工程量配置兼容解析: block_di={}, tag={}",
                  block.block_di(), p.tag);
    }
    if (item.has_bit_index()) {
      p.byteIndex = item.has_byte_index() ? item.byte_index() : 0;
      p.bitIndex = item.bit_index();
    }

    auto pointIt = byTag_.find(p.tag);
    if (pointIt != byTag_.end()) {
      if (!isSameDefinition(pointIt->second, p)) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块与单点定义不一致");
      }
    }

    BlockItem blockItem;
    blockItem.point = p;
    blockItem.offset = offset;
    blockItem.trimRightSpace = item.has_trim_right_space() ? item.trim_right_space() : true;

    blockDef.items.push_back(blockItem);
    offset += p.dataLen;
  }

  if (offset != blockDef.dataLen) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "数据块长度与子项长度之和不一致");
  }

  blocks_.push_back(blockDef);
  blockDiSet_.insert(blockDef.diText);
  for (std::size_t i = 0; i < blockDef.items.size(); ++i) {
    const auto& item = blockDef.items[i];
    blockItemByTag_[item.point.tag] = {blocks_.size() - 1, i};
    blockTags_.insert(item.point.tag);
    auto pointIt = byTag_.find(item.point.tag);
    if (pointIt != byTag_.end()) {
      LOG_WARNING("DLT645 点表存在读块写点冲突: tag={}, 读使用数据块, 写使用单点", item.point.tag);
    }
    LOG_DEBUG("DLT645 数据块写入子项: block_di={}, tag={}, offset={}, data_len={}, scale={}, 工程量偏移={}, deadband={}",
              blockDef.diText,
              item.point.tag,
              item.offset,
              item.point.dataLen,
              item.point.scale.ToString(),
              item.point.offset.ToString(),
              item.point.deadband.ToString());
  }
  LOG_INFO("DLT645 点表写入数据块: block_di={}, 发送DI={}, data_len={}, item_count={}",
           blockDef.diText, formatHex(blockDef.diBytes), blockDef.dataLen, blockDef.items.size());
  return grpc::Status::OK;
}

}  // namespace DLT645
