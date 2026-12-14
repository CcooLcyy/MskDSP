#include "DataCenterCore.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <utility>
#include <vector>

#include "DataCenterQuality.hpp"
#include "mskdsp/Decimal20.hpp"

namespace DataCenter {
int64_t DataCenterCore::nowMs() {
  auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
  return now.time_since_epoch().count();
}

void DataCenterCore::recordRoutedUpdates(size_t count) {
  if (count == 0) {
    return;
  }

  constexpr int64_t kThroughputWindowMs = 60 * 1000;
  const auto timestampMs = nowMs();
  const auto bucketTimestampMs = (timestampMs / 1000) * 1000;
  while (!throughputBuckets_.empty() &&
         throughputBuckets_.front().timestampMs < bucketTimestampMs - kThroughputWindowMs + 1000) {
    throughputBuckets_.pop_front();
  }

  if (!throughputBuckets_.empty() && throughputBuckets_.back().timestampMs == bucketTimestampMs) {
    throughputBuckets_.back().routedPoints += static_cast<uint64_t>(count);
  } else {
    throughputBuckets_.push_back(ThroughputBucket{
        .timestampMs = bucketTimestampMs,
        .routedPoints = static_cast<uint64_t>(count),
    });
  }
}

grpc::Status DataCenterCore::Publish(const DataCenterProto::PublishRequest &request, std::vector<DataCenterProto::PointUpdate> *outUpdates) {
  if (outUpdates == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "outUpdates 为空");
  }
  auto status = validateEndpoint(request.conn_id(), request.tag());
  if (!status.ok()) {
    return status;
  }
  if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }

  int64_t tsMs = request.ts_ms();
  if (tsMs <= 0) {
    tsMs = nowMs();
  }

  outUpdates->clear();
  DataCenterProto::Quality quality;
  status = detail::NormalizeQuality(request, &quality);
  if (!status.ok()) {
    return status;
  }
  auto connIt = connections_.find(request.conn_id());
  if (connIt == connections_.end()) {
    return grpc::Status(grpc::StatusCode::NOT_FOUND, "conn_id 未在连接注册表中找到，无法匹配稳定路由");
  }
  StableEndpointKey src{connIt->second.module_name(), connIt->second.conn_name(), request.tag()};
  auto it = routes_.find(src);
  if (it != routes_.end()) {
    for (const auto &dst : it->second) {
      if (!tryResolveConnId(dst, nullptr)) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "目的连接未在连接注册表中找到，无法生成路由更新");
      }
    }
  }

  if (sourceUpdateSequence_ == std::numeric_limits<uint64_t>::max()) {
    return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "源端最新值 sequence 已耗尽");
  }
  DataCenterProto::SourcePointUpdate sourceUpdate;
  sourceUpdate.set_conn_id(request.conn_id());
  sourceUpdate.set_tag(request.tag());
  sourceUpdate.mutable_value()->CopyFrom(request.value());
  sourceUpdate.set_ts_ms(tsMs);
  detail::CopyQuality(request, quality, &sourceUpdate);
  sourceUpdate.set_sequence(++sourceUpdateSequence_);
  latestBySrc_[EndpointKey{request.conn_id(), request.tag()}] = std::move(sourceUpdate);

  if (it == routes_.end()) {
    return grpc::Status::OK;
  }

  outUpdates->reserve(it->second.size());
  for (const auto &dst : it->second) {
    uint32_t dstConnId = 0;
    (void)tryResolveConnId(dst, &dstConnId);
    DataCenterProto::PointUpdate update;
    update.set_src_conn_id(request.conn_id());
    update.set_src_tag(request.tag());
    update.set_dst_conn_id(dstConnId);
    update.set_dst_tag(dst.tag);
    update.mutable_value()->CopyFrom(request.value());
    update.set_ts_ms(tsMs);
    detail::CopyQuality(request, quality, &update);

    latestByDst_[EndpointKey{dstConnId, dst.tag}] = update;
    outUpdates->emplace_back(std::move(update));
  }
  recordRoutedUpdates(outUpdates->size());
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::BatchPublish(const DataCenterProto::BatchPublishRequest &request, std::vector<DataCenterProto::PointUpdate> *outUpdates) {
  if (outUpdates == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "outUpdates 为空");
  }
  outUpdates->clear();

  std::vector<DataCenterProto::Quality> qualities;
  qualities.reserve(static_cast<size_t>(request.points_size()));
  for (const auto &point : request.points()) {
    DataCenterProto::Quality quality;
    auto qualityStatus = detail::NormalizeQuality(point, &quality);
    if (!qualityStatus.ok()) {
      return qualityStatus;
    }
    qualities.push_back(quality);
    auto status = validateEndpoint(point.conn_id(), point.tag());
    if (!status.ok()) {
      return status;
    }
    if (point.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
    }
  }

  size_t estimatedUpdates = 0;
  for (const auto &point : request.points()) {
    auto connIt = connections_.find(point.conn_id());
    if (connIt == connections_.end()) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "conn_id 未在连接注册表中找到，无法匹配稳定路由");
    }
    StableEndpointKey src{connIt->second.module_name(), connIt->second.conn_name(), point.tag()};
    auto it = routes_.find(src);
    if (it == routes_.end()) {
      continue;
    }
    for (const auto &dst : it->second) {
      if (!tryResolveConnId(dst, nullptr)) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "目的连接未在连接注册表中找到，无法生成路由更新");
      }
    }
    estimatedUpdates += it->second.size();
  }

  const auto pointsCount = static_cast<uint64_t>(request.points_size());
  if (pointsCount > std::numeric_limits<uint64_t>::max() - sourceUpdateSequence_) {
    return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "源端最新值 sequence 已耗尽");
  }

  std::vector<DataCenterProto::SourcePointUpdate> sourceUpdates;
  sourceUpdates.reserve(static_cast<size_t>(request.points_size()));
  outUpdates->reserve(estimatedUpdates);

  uint64_t nextSourceSequence = sourceUpdateSequence_;
  size_t pointIndex = 0;

  for (const auto &point : request.points()) {
    const auto quality = qualities[pointIndex++];
    auto connIt = connections_.find(point.conn_id());
    if (connIt == connections_.end()) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "conn_id 未在连接注册表中找到，无法匹配稳定路由");
    }
    int64_t tsMs = point.ts_ms();
    if (tsMs <= 0) {
      tsMs = nowMs();
    }

    DataCenterProto::SourcePointUpdate sourceUpdate;
    sourceUpdate.set_conn_id(point.conn_id());
    sourceUpdate.set_tag(point.tag());
    sourceUpdate.mutable_value()->CopyFrom(point.value());
    sourceUpdate.set_ts_ms(tsMs);
    detail::CopyQuality(point, quality, &sourceUpdate);
    sourceUpdate.set_sequence(++nextSourceSequence);
    sourceUpdates.emplace_back(std::move(sourceUpdate));

    StableEndpointKey src{connIt->second.module_name(), connIt->second.conn_name(), point.tag()};
    auto it = routes_.find(src);
    if (it == routes_.end()) {
      continue;
    }

    for (const auto &dst : it->second) {
      uint32_t dstConnId = 0;
      if (!tryResolveConnId(dst, &dstConnId)) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "目的连接未在连接注册表中找到，无法生成路由更新");
      }
      DataCenterProto::PointUpdate update;
      update.set_src_conn_id(point.conn_id());
      update.set_src_tag(point.tag());
      update.set_dst_conn_id(dstConnId);
      update.set_dst_tag(dst.tag);
      update.mutable_value()->CopyFrom(point.value());
      update.set_ts_ms(tsMs);
      detail::CopyQuality(point, quality, &update);
      outUpdates->emplace_back(std::move(update));
    }
  }

  for (const auto &sourceUpdate : sourceUpdates) {
    latestBySrc_[EndpointKey{sourceUpdate.conn_id(), sourceUpdate.tag()}] = sourceUpdate;
  }
  sourceUpdateSequence_ = nextSourceSequence;

  for (const auto &update : *outUpdates) {
    EndpointKey dst{update.dst_conn_id(), update.dst_tag()};
    latestByDst_[std::move(dst)] = update;
  }
  recordRoutedUpdates(outUpdates->size());
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::ResolveCommandRoute(
    const DataCenterProto::ExecuteCommandRequest &request,
    DataCenterProto::ExecuteCommandResponse *out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  out->Clear();
  if (!request.has_src()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "src 不能为空");
  }
  if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }

  DataCenterProto::Quality quality;
  auto status = detail::NormalizeQuality(request, &quality);
  if (!status.ok()) {
    return status;
  }
  StableEndpointKey src;
  uint32_t srcConnId = 0;
  status = resolveEndpoint(request.src(), &src, &srcConnId);
  if (!status.ok()) {
    return status;
  }

  auto it = routes_.find(src);
  if (it == routes_.end() || it->second.empty()) {
    out->set_status(DataCenterProto::COMMAND_NO_ROUTE);
    out->set_reason("命令源端点未匹配到路由");
    return grpc::Status::OK;
  }
  std::vector<const StableEndpointKey *> businessDsts;
  businessDsts.reserve(it->second.size());
  for (const auto &dst : it->second) {
    businessDsts.emplace_back(&dst);
  }
  if (businessDsts.empty()) {
    out->set_status(DataCenterProto::COMMAND_NO_ROUTE);
    out->set_reason("命令源端点未匹配到业务路由");
    return grpc::Status::OK;
  }
  if (businessDsts.size() != 1) {
    out->set_status(DataCenterProto::COMMAND_AMBIGUOUS_ROUTE);
    out->set_reason("命令源端点匹配到多条业务路由，无法形成单一协议确认");
    return grpc::Status::OK;
  }

  const auto &dst = *businessDsts.front();
  uint32_t dstConnId = 0;
  if (!tryResolveConnId(dst, &dstConnId)) {
    out->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
    out->set_reason("目的连接未在连接注册表中找到");
    return grpc::Status::OK;
  }

  auto *respDst = out->mutable_dst();
  respDst->set_module_name(dst.moduleName);
  respDst->set_conn_name(dst.connName);
  respDst->set_conn_id(dstConnId);
  respDst->set_tag(dst.tag);
  out->set_status(DataCenterProto::COMMAND_STATUS_UNSPECIFIED);

  switch (request.value().kind_case()) {
    case DataCenterProto::PointValue::kDoubleValue:
      out->set_requested_value(request.value().double_value());
      break;
    case DataCenterProto::PointValue::kIntValue:
      out->set_requested_value(static_cast<double>(request.value().int_value()));
      break;
    case DataCenterProto::PointValue::kBoolValue:
      out->set_requested_value(request.value().bool_value() ? 1.0 : 0.0);
      break;
    case DataCenterProto::PointValue::kDecimalValue: {
      auto decimal = mskdsp::numeric::Decimal20::Parse(
          request.value().decimal_value());
      if (!decimal.has_value()) {
        return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            std::format("命令 decimal_value 解析失败: {}",
                        mskdsp::numeric::DecimalErrorMessage(decimal.error())));
      }
      auto boundary = decimal->ToDouble();
      if (!boundary.has_value()) {
        return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            std::format("命令精确十进制值无法转换到兼容 double 状态边界: {}",
                        mskdsp::numeric::DecimalErrorMessage(boundary.error())));
      }
      out->set_requested_value_decimal(decimal->ToFixedString());
      out->set_requested_value(*boundary);
      break;
    }
    case DataCenterProto::PointValue::kStringValue:
    case DataCenterProto::PointValue::kBytesValue:
    case DataCenterProto::PointValue::KIND_NOT_SET:
    default:
      break;
  }
  (void)srcConnId;
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::StoreAcceptedCommand(
    const DataCenterProto::ExecuteCommandRequest &request,
    const DataCenterProto::Endpoint &dst) {
  if (!request.has_src()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "src 不能为空");
  }
  if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }
  if (dst.conn_id() == 0 || dst.tag().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst 不能为空");
  }

  DataCenterProto::Quality quality;
  auto status = detail::NormalizeQuality(request, &quality);
  if (!status.ok()) {
    return status;
  }
  StableEndpointKey src;
  uint32_t srcConnId = 0;
  status = resolveEndpoint(request.src(), &src, &srcConnId);
  if (!status.ok()) {
    return status;
  }
  int64_t tsMs = request.ts_ms();
  if (tsMs <= 0) {
    tsMs = nowMs();
  }

  DataCenterProto::PointUpdate update;
  update.set_src_conn_id(srcConnId);
  update.set_src_tag(src.tag);
  update.set_dst_conn_id(dst.conn_id());
  update.set_dst_tag(dst.tag());
  update.mutable_value()->CopyFrom(request.value());
  update.set_ts_ms(tsMs);
  detail::CopyQuality(request, quality, &update);
  latestByDst_[EndpointKey{dst.conn_id(), dst.tag()}] = std::move(update);
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::CopyVisiblePoints(uint32_t connId, bool destination,
                                               const std::vector<std::string> &tags,
                                               std::vector<DataCenterProto::VisiblePointChange> &points) const {
  if (!connections_.contains(connId)) {
    return {grpc::StatusCode::NOT_FOUND, "可见点所属连接未注册"};
  }
  points.clear();
  points.resize(tags.size());
  const auto copy = [&](const auto &cache) {
    for (size_t index = 0; index < tags.size(); ++index) {
      const auto it = cache.find(EndpointKey{connId, tags[index]});
      if (it == cache.end()) continue;
      const auto &source = it->second;
      auto &point = points[index];
      point.set_index(static_cast<uint32_t>(index));
      *point.mutable_value() = source.value();
      point.set_ts_ms(source.ts_ms());
      detail::CopyQuality(source, source.quality(), &point);
      if constexpr (requires { source.sequence(); }) {
        point.set_sequence(source.sequence());
      }
    }
  };
  if (destination) copy(latestByDst_);
  else copy(latestBySrc_);
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::GetLatest(const DataCenterProto::GetLatestRequest &request, DataCenterProto::GetLatestResponse *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (request.conn_id() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }
  for (const auto &tag : request.tags()) {
    if (tag.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags 包含空字符串");
    }
  }

  std::unordered_set<std::string> filter;
  if (request.tags_size() > 0) {
    filter.reserve(static_cast<size_t>(request.tags_size()));
    for (const auto &tag : request.tags()) {
      filter.emplace(tag);
    }
  }

  std::vector<DataCenterProto::PointUpdate> tmp;
  for (const auto &[dst, update] : latestByDst_) {
    if (dst.connId != request.conn_id()) {
      continue;
    }
    if (!filter.empty() && !filter.contains(dst.tag)) {
      continue;
    }
    tmp.emplace_back(update);
  }

  std::sort(tmp.begin(), tmp.end(), [](const auto &a, const auto &b) { return a.dst_tag() < b.dst_tag(); });

  out->Clear();
  for (const auto &update : tmp) {
    *out->add_updates() = update;
  }
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::GetSourceLatest(
    const DataCenterProto::GetSourceLatestRequest &request,
    DataCenterProto::GetSourceLatestResponse *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (request.conn_id() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }
  for (const auto &tag : request.tags()) {
    if (tag.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags 包含空字符串");
    }
  }
  if (!connections_.contains(request.conn_id())) {
    return grpc::Status(grpc::StatusCode::NOT_FOUND, "conn_id 未在连接注册表中找到");
  }

  std::unordered_set<std::string> filter;
  if (request.tags_size() > 0) {
    filter.reserve(static_cast<size_t>(request.tags_size()));
    for (const auto &tag : request.tags()) {
      filter.emplace(tag);
    }
  }

  std::vector<DataCenterProto::SourcePointUpdate> tmp;
  for (const auto &[src, update] : latestBySrc_) {
    if (src.connId != request.conn_id()) {
      continue;
    }
    if (!filter.empty() && !filter.contains(src.tag)) {
      continue;
    }
    tmp.emplace_back(update);
  }
  std::sort(tmp.begin(), tmp.end(), [](const auto &a, const auto &b) { return a.tag() < b.tag(); });

  out->Clear();
  for (const auto &update : tmp) {
    *out->add_updates() = update;
  }
  return grpc::Status::OK;
}

DataCenterProto::ThroughputSnapshot DataCenterCore::GetThroughputSnapshot() const {
  constexpr int64_t kThroughputWindowMs = 60 * 1000;
  const auto now = nowMs();
  const auto currentBucketTimestampMs = (now / 1000) * 1000;
  const auto oldestBucketTimestampMs = currentBucketTimestampMs - kThroughputWindowMs + 1000;

  DataCenterProto::ThroughputSnapshot snapshot;
  snapshot.set_process_start_time_ms(processStartTimeMs_);
  snapshot.set_updated_at_ms(now);

  uint64_t peak = 0;
  for (const auto &bucket : throughputBuckets_) {
    if (bucket.timestampMs < oldestBucketTimestampMs || bucket.timestampMs > currentBucketTimestampMs) {
      continue;
    }
    auto *sample = snapshot.add_samples();
    sample->set_timestamp_ms(bucket.timestampMs);
    sample->set_routed_points_per_second(bucket.routedPoints);
    peak = std::max(peak, bucket.routedPoints);
    if (bucket.timestampMs == currentBucketTimestampMs) {
      snapshot.set_current_points_per_second(bucket.routedPoints);
    }
  }
  snapshot.set_peak_points_per_second(peak);
  return snapshot;
}
}  // namespace DataCenter
