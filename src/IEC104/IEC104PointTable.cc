#include "IEC104PointTable.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

#include "Logger.h"

namespace IEC104 {
namespace {

std::expected<mskdsp::numeric::Decimal20, mskdsp::numeric::DecimalError>
pointDecimal(std::string_view decimalText, double legacyValue) {
  return mskdsp::numeric::ParseConfiguredDecimal(decimalText, legacyValue);
}

grpc::Status validateDecimalField(std::string_view fieldName,
                                  std::string_view decimalText,
                                  double legacyValue) {
  auto value = pointDecimal(decimalText, legacyValue);
  if (value) {
    return grpc::Status::OK;
  }
  return grpc::Status(
      grpc::StatusCode::INVALID_ARGUMENT,
      std::format("{} 的十进制配置非法: {}", fieldName,
                  mskdsp::numeric::DecimalErrorMessage(value.error())));
}

void applyEngineeringConfig(const IEC104Proto::Point& source,
                            PointTable::Point* target) {
  if (target == nullptr) {
    return;
  }
  target->fixedValueEnabled = source.fixed_value_enabled();
  target->fixedValue = source.fixed_value();
  target->soeEnabled = source.type() == IEC104Proto::POINT_TYPE_SINGLE &&
                       target->businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION &&
                       (!source.has_soe_enabled() || source.soe_enabled());
  if (target->fixedValueEnabled) {
    LOG_INFO("IEC104 点表启用逐点固定报文值: tag={}, ioa={}, 固定值={}，倍率偏移保留但不参与发送换算",
             source.tag(), source.ioa(), target->fixedValue);
  }
  if (source.type() != IEC104Proto::POINT_TYPE_FLOAT) {
    target->scale = mskdsp::numeric::Decimal20::FromInt64(1).value();
    target->offset = mskdsp::numeric::Decimal20{};
    target->deadband = mskdsp::numeric::Decimal20{};
    return;
  }
  target->scale = pointDecimal(source.scale_decimal(), source.scale()).value();
  if (target->scale.IsZero()) {
    target->scale = mskdsp::numeric::Decimal20::FromInt64(1).value();
  }
  target->offset = pointDecimal(source.offset_decimal(), source.offset()).value();
  target->deadband = pointDecimal(source.deadband_decimal(), source.deadband()).value();
  if (!source.scale_decimal().empty() || !source.offset_decimal().empty() ||
      !source.deadband_decimal().empty()) {
    LOG_INFO("IEC104 点表优先使用精确十进制工程量配置: tag={}, ioa={}",
             source.tag(), source.ioa());
  }
}

}  // namespace

IEC104Proto::PointBusinessType PointTable::InferBusinessType(
    uint32_t ioa, IEC104Proto::PointType type) {
  (void)type;
  if (ioa >= 1 && ioa <= 0x4000) {
    return IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION;
  }
  if (ioa >= 0x4001 && ioa <= 0x5000) {
    return IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY;
  }
  if (ioa >= 0x6001 && ioa <= 0x6100) {
    return IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL;
  }
  if (ioa >= 0x6201 && ioa <= 0x6400) {
    return IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST;
  }
  if (ioa >= 0xA000 && ioa <= 0xBFFF) {
    return IEC104Proto::POINT_BUSINESS_TYPE_PARAMETER;
  }
  return IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
}

bool PointTable::IsSimulationBusinessType(IEC104Proto::PointBusinessType businessType) {
  return businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION
      || businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY;
}

grpc::Status PointTable::Upsert(const google::protobuf::RepeatedPtrField<IEC104Proto::Point>& points, bool replace) {
  pageIndex_.Reset();
  if (replace) {
    byTag_.clear();
    tagByIoa_.clear();
  }

  for (const auto& point : points) {
    auto status = validatePoint(point);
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
  return grpc::Status::OK;
}

grpc::Status PointTable::validatePoint(const IEC104Proto::Point& point) const {
  if (point.tag().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tag 不能为空");
  }
  if (point.ioa() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "ioa 不能为空");
  }
  if (point.type() == IEC104Proto::POINT_TYPE_UNSPECIFIED) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "point_type 不能为空");
  }
  if (point.type() != IEC104Proto::POINT_TYPE_FLOAT && point.type() != IEC104Proto::POINT_TYPE_SINGLE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "point_type 不支持");
  }
  auto status = validateDecimalField("scale_decimal", point.scale_decimal(), point.scale());
  if (!status.ok()) {
    return status;
  }
  status = validateDecimalField("offset_decimal", point.offset_decimal(), point.offset());
  if (!status.ok()) {
    return status;
  }
  status = validateDecimalField("deadband_decimal", point.deadband_decimal(), point.deadband());
  if (!status.ok()) {
    return status;
  }
  switch (point.business_type()) {
  case IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED:
  case IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION:
  case IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY:
  case IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST:
  case IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL:
  case IEC104Proto::POINT_BUSINESS_TYPE_PARAMETER:
    break;
  default:
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "business_type 不支持");
  }
  if (point.remote_control_type() != IEC104Proto::REMOTE_CONTROL_TYPE_UNSPECIFIED
      && point.remote_control_type() != IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE
      && point.remote_control_type() != IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "remote_control_type 不支持");
  }
  if (point.command_execution_mode() != IEC104Proto::COMMAND_EXECUTION_MODE_UNSPECIFIED
      && point.command_execution_mode() != IEC104Proto::COMMAND_EXECUTION_MODE_DIRECT
      && point.command_execution_mode() != IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "command_execution_mode 不支持");
  }
  const auto effectiveBusinessType = point.business_type() == IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED
      ? InferBusinessType(point.ioa(), point.type())
      : point.business_type();
  if (point.fixed_value_enabled()) {
    if (!IsSimulationBusinessType(effectiveBusinessType)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "仅遥测或遥信上报点允许启用固定值");
    }
    if (!std::isfinite(point.fixed_value())) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "固定值必须为有限数值");
    }
    if (point.type() == IEC104Proto::POINT_TYPE_FLOAT &&
        std::abs(point.fixed_value()) > std::numeric_limits<float>::max()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "固定值超出 IEC104 单精度浮点数范围");
    }
    if (point.type() == IEC104Proto::POINT_TYPE_SINGLE &&
        point.fixed_value() != 0 && point.fixed_value() != 1) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "遥信固定值仅允许 0 或 1");
    }
  }
  if (effectiveBusinessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL
      && point.remote_control_type() == IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "非遥控点不能配置双点遥控");
  }
  return grpc::Status::OK;
}

namespace {
void applyRemoteControlOptions(const IEC104Proto::Point& source, PointTable::Point* target) {
  if (target == nullptr) {
    return;
  }
  target->remoteControlType = source.remote_control_type() == IEC104Proto::REMOTE_CONTROL_TYPE_UNSPECIFIED
      ? IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE
      : source.remote_control_type();
  target->commandExecutionMode = source.command_execution_mode() == IEC104Proto::COMMAND_EXECUTION_MODE_UNSPECIFIED
      ? IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE
      : source.command_execution_mode();
  if (target->businessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL) {
    target->remoteControlType = IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE;
    target->commandExecutionMode = IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
  }
}
}  // namespace

grpc::Status PointTable::insertOrUpdatePoint(const IEC104Proto::Point& point) {
  auto existingTag = byTag_.find(point.tag());
  auto existingIoa = tagByIoa_.find(point.ioa());

  if (existingTag == byTag_.end() && existingIoa == tagByIoa_.end()) {
    Point p;
    p.tag = point.tag();
    p.ioa = point.ioa();
    p.type = point.type();
    const bool inferredBusinessType =
        point.business_type() == IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
    p.businessType = inferredBusinessType ? InferBusinessType(p.ioa, p.type)
                                          : point.business_type();
    if (inferredBusinessType) {
      LOG_DEBUG("IEC104 按 IOA 推导点表业务类型: tag={}, ioa=0x{:06X}, business_type={}",
                p.tag, p.ioa, static_cast<int>(p.businessType));
    }
    applyEngineeringConfig(point, &p);
    applyRemoteControlOptions(point, &p);
    byTag_.emplace(p.tag, p);
    tagByIoa_.emplace(p.ioa, p.tag);
    return grpc::Status::OK;
  }

  if (existingTag != byTag_.end() && existingTag->second.ioa != point.ioa()) {
    return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "tag 已映射到其他 ioa");
  }
  if (existingIoa != tagByIoa_.end() && existingIoa->second != point.tag()) {
    return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "ioa 已映射到其他 tag");
  }

  Point p;
  p.tag = point.tag();
  p.ioa = point.ioa();
  p.type = point.type();
  const bool inferredBusinessType =
      point.business_type() == IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
  p.businessType = inferredBusinessType ? InferBusinessType(p.ioa, p.type)
                                        : point.business_type();
  if (inferredBusinessType) {
    LOG_DEBUG("IEC104 按 IOA 推导点表业务类型: tag={}, ioa=0x{:06X}, business_type={}",
              p.tag, p.ioa, static_cast<int>(p.businessType));
  }
  applyEngineeringConfig(point, &p);
  applyRemoteControlOptions(point, &p);
  byTag_[p.tag] = p;
  tagByIoa_[p.ioa] = p.tag;
  return grpc::Status::OK;
}

std::optional<PointTable::Point> PointTable::FindByTag(const std::string& tag) const {
  auto it = byTag_.find(tag);
  if (it == byTag_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<PointTable::Point> PointTable::FindByIoa(uint32_t ioa) const {
  auto it = tagByIoa_.find(ioa);
  if (it == tagByIoa_.end()) {
    return std::nullopt;
  }
  return FindByTag(it->second);
}

std::string PointTable::TagByIoa(uint32_t ioa) const {
  const auto it = tagByIoa_.find(ioa);
  return it == tagByIoa_.end() ? std::string{} : it->second;
}

std::vector<std::string> PointTable::Tags() const {
  std::vector<std::string> tags;
  tags.reserve(byTag_.size());
  for (const auto& [tag, _] : byTag_) {
    tags.emplace_back(tag);
  }
  std::sort(tags.begin(), tags.end());
  return tags;
}

namespace {
void writePoint(const PointTable::Point& p, IEC104Proto::Point* dst) {
  dst->set_tag(p.tag);
  dst->set_ioa(p.ioa);
  dst->set_type(p.type);
  dst->set_business_type(p.businessType);
  dst->set_scale(*p.scale.ToDouble());
  dst->set_offset(*p.offset.ToDouble());
  dst->set_deadband(*p.deadband.ToDouble());
  dst->set_scale_decimal(p.scale.ToFixedString());
  dst->set_offset_decimal(p.offset.ToFixedString());
  dst->set_deadband_decimal(p.deadband.ToFixedString());
  dst->set_fixed_value_enabled(p.fixedValueEnabled);
  dst->set_fixed_value(p.fixedValue);
  dst->set_remote_control_type(p.remoteControlType);
  dst->set_command_execution_mode(p.commandExecutionMode);
  if (p.type == IEC104Proto::POINT_TYPE_SINGLE &&
      p.businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION) {
    dst->set_soe_enabled(p.soeEnabled);
  }
}
}  // namespace

void PointTable::ToProto(const std::string& connName, IEC104Proto::PointTable* out) const {
  if (!out) return;
  out->Clear();
  out->set_conn_name(connName);
  for (const auto& tag : Tags()) writePoint(byTag_.at(tag), out->add_points());
}

grpc::Status PointTable::ReadPage(const IEC104Proto::PointPageQuery& query, IEC104Proto::PointTable* out) const {
  if ((query.has_point_type() && !IEC104Proto::PointType_IsValid(query.point_type())) ||
      (query.has_ioa_category() && !IEC104Proto::PointBusinessType_IsValid(query.ioa_category()))) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "IEC104 点表筛选类型无效"};
  }
  const auto search = mskdsp::display::PointSearchText(query.search());
  auto matches = [&](const Point& point) {
    if (query.has_point_type() && point.type != query.point_type()) return false;
    if (query.has_ioa_category() && InferBusinessType(point.ioa, point.type) != query.ioa_category()) return false;
    return mskdsp::display::PointTextContains(point.tag, search) ||
           std::to_string(point.ioa).contains(search) || std::format("0x{:06x}", point.ioa).contains(search);
  };
  auto before = [&](const Point& left, const Point& right) {
    if (query.sort().empty() || left.ioa == right.ioa) return left.tag < right.tag;
    return query.sort() == "ascend" ? left.ioa < right.ioa : left.ioa > right.ioa;
  };
  out->mutable_page()->set_point_count(byTag_.size());
  return pageIndex_.ReadPoints(query, byTag_, matches, before,
      [&](const Point& point) { writePoint(point, out->add_points()); }, out->mutable_page());
}

}  // namespace IEC104
