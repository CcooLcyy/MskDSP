#include "DataCenterCore.h"

#include <algorithm>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Logger.h"

namespace DataCenter {
DataCenterCore::AgcRoute DataCenterCore::resolveAgcDispatch(
    const DataCenterProto::PointUpdate &command) const {
  const auto &dispatch = command.agc_dispatch();
  if (dispatch.token().empty() || dispatch.measurement_tag().empty()) return {};
  const auto target = agcCommandRoutes_.find({command.src_conn_id(), command.src_tag()});
  const auto binding = agcMeasurementRoutes_.find({command.src_conn_id(), dispatch.measurement_tag()});
  if (target == agcCommandRoutes_.end() || binding == agcMeasurementRoutes_.end()) return {};
  const auto &write = target->second;
  const auto &read = binding->second.source;
  if (write.device.connId != command.dst_conn_id() || write.device.tag != command.dst_tag() ||
      read.device.connId != write.device.connId || read.device.tag == write.device.tag) {
    return {};
  }
  // 拓扑版本单调递增，任一方向失效后再恢复，配对版本都会前进。
  return {read.device, std::max(write.revision, read.revision)};
}

bool DataCenterCore::matchesAgcDispatch(const DataCenterProto::PointUpdate &command) const {
  const auto &dispatch = command.agc_dispatch();
  const auto route = resolveAgcDispatch(command);
  return route.revision != 0 && route.revision == dispatch.route_revision() &&
         route.device.connId == dispatch.measurement_conn_id() && route.device.tag == dispatch.measurement_point();
}

void DataCenterCore::rebuildAgcPowerRoutes() {
  pages_.invalidateTopology();
  // 只在拓扑变化时重建双向索引。无关路由变更时，原有端点保留各自的版本。
  ++agcRouteRevision_;
  decltype(agcCommandRoutes_) commands;
  decltype(agcMeasurementRoutes_) measurements;
  std::unordered_map<EndpointKey, size_t, EndpointKeyHash> writerCounts;
  for (const auto &[src, destinations] : routes_) {
    if (src.moduleName == "AGC" && destinations.size() == 1) {
      const auto &dst = *destinations.begin();
      uint32_t groupId = 0;
      uint32_t deviceId = 0;
      if (dst.moduleName == "ModbusRTU" && tryResolveConnId(src, &groupId) && tryResolveConnId(dst, &deviceId)) {
        const EndpointKey key{groupId, src.tag};
        auto &write = commands[key];
        write = {{deviceId, dst.tag}, agcRouteRevision_};
        const auto old = agcCommandRoutes_.find(key);
        if (old != agcCommandRoutes_.end() && old->second.device == write.device) {
          write.revision = old->second.revision;
        }
      }
    }
    for (const auto &dst : destinations) {
      if (dst.moduleName == "ModbusRTU") {
        uint32_t deviceId = 0;
        if (tryResolveConnId(dst, &deviceId)) ++writerCounts[{deviceId, dst.tag}];
      }
      uint32_t groupId = 0;
      if (dst.moduleName != "AGC" || !tryResolveConnId(dst, &groupId)) continue;
      auto [it, unique] = measurements.try_emplace(EndpointKey{groupId, dst.tag});
      uint32_t deviceId = 0;
      if (unique && src.moduleName == "ModbusRTU" && tryResolveConnId(src, &deviceId)) {
        auto &read = it->second.source;
        read = {{deviceId, src.tag}, agcRouteRevision_};
        const auto old = agcMeasurementRoutes_.find(it->first);
        if (old != agcMeasurementRoutes_.end() && old->second.source.device == read.device) {
          read.revision = old->second.source.revision;
        }
      } else {
        it->second.source = {};
      }
    }
  }
  agcCommandRoutes_ = std::move(commands);
  agcMeasurementRoutes_ = std::move(measurements);

  // 仅向分档计算暴露唯一的设备写入来源，不改变普通转发与写后反馈的语义。
  std::vector<mskdsp::agc::WriteRoute> writes, reads;
  const auto append = [this](auto &out, const EndpointKey &key, const AgcRoute &route) {
    const auto it = connections_.find(route.device.connId);
    if (it != connections_.end()) {
      out.push_back({key.connId, key.tag, route.device.connId, it->second.conn_name(), route.device.tag, route.revision});
    }
  };
  for (const auto &[key, write] : agcCommandRoutes_) {
    if (writerCounts[write.device] == 1) append(writes, key, write);
  }
  for (const auto &[key, read] : agcMeasurementRoutes_) append(reads, key, read.source);
  agcWriteRoutes_.Replace(std::move(writes), std::move(reads));

  // 配对失效时丢弃整条命令，避免重订阅把旧设点当普通写重放。
  const auto removed = std::erase_if(latestByDst_, [this](const auto &entry) {
    const auto &command = entry.second;
    if (!command.has_agc_dispatch()) return false;
    if (!matchesAgcDispatch(command)) return true;
    agcMeasurementRoutes_.at({command.src_conn_id(), command.agc_dispatch().measurement_tag()}).command = entry.first;
    return false;
  });
  LOG_DEBUG("DataCenter 已更新 AGC 有功路由索引: 版本={}, 量测端点数={}, 清除失效命令数={}",
            agcRouteRevision_, agcMeasurementRoutes_.size(), removed);
}

grpc::Status DataCenterCore::UpsertRoutes(const DataCenterProto::UpsertRoutesRequest &request) {
  std::unordered_map<StableEndpointKey, StableEndpointKeySet, StableEndpointKeyHash> next;
  if (!request.replace()) {
    next = routes_;
  }

  for (const auto &route : request.routes()) {
    StableEndpointKey src;
    auto status = resolveEndpoint(route.src(), &src, nullptr);
    if (!status.ok()) {
      return status;
    }
    StableEndpointKey dst;
    status = resolveEndpoint(route.dst(), &dst, nullptr);
    if (!status.ok()) {
      return status;
    }
    status = validateEndpointAgainstConnTags(src);
    if (!status.ok()) {
      return status;
    }
    status = validateEndpointAgainstConnTags(dst);
    if (!status.ok()) {
      return status;
    }

    next[std::move(src)].emplace(std::move(dst));
  }
  if (routes_ != next) {
    routes_ = std::move(next);
    rebuildAgcPowerRoutes();
  }
  return grpc::Status::OK;
}

grpc::Status DataCenterCore::DeleteRoutes(const DataCenterProto::DeleteRoutesRequest &request) {
  auto next = routes_;
  for (const auto &route : request.routes()) {
    StableEndpointKey src;
    auto status = resolveEndpoint(route.src(), &src, nullptr);
    if (!status.ok()) {
      return status;
    }
    StableEndpointKey dst;
    status = resolveEndpoint(route.dst(), &dst, nullptr);
    if (!status.ok()) {
      return status;
    }

    auto srcIt = next.find(src);
    if (srcIt == next.end()) {
      continue;
    }
    srcIt->second.erase(dst);
    if (srcIt->second.empty()) {
      next.erase(srcIt);
    }
  }
  if (routes_ != next) {
    routes_ = std::move(next);
    rebuildAgcPowerRoutes();
  }
  return grpc::Status::OK;
}

DataCenterProto::ListRoutesResponse DataCenterCore::ListRoutes(const DataCenterProto::ListRoutesRequest &request) const {
  std::vector<DataCenterProto::Route> tmp;
  for (const auto &[src, dstSet] : routes_) {
    uint32_t srcConnId = 0;
    (void)tryResolveConnId(src, &srcConnId);
    if (request.src_conn_id() != 0 && request.src_conn_id() != srcConnId) {
      continue;
    }
    if (!request.src_tag().empty() && request.src_tag() != src.tag) {
      continue;
    }
    for (const auto &dst : dstSet) {
      uint32_t dstConnId = 0;
      (void)tryResolveConnId(dst, &dstConnId);
      if (request.dst_conn_id() != 0 && request.dst_conn_id() != dstConnId) {
        continue;
      }
      if (!request.dst_tag().empty() && request.dst_tag() != dst.tag) {
        continue;
      }
      DataCenterProto::Route route;
      *route.mutable_src() = dumpEndpoint(src);
      *route.mutable_dst() = dumpEndpoint(dst);
      tmp.emplace_back(std::move(route));
    }
  }

  std::sort(tmp.begin(), tmp.end(), [](const auto &a, const auto &b) {
    return std::make_tuple(a.src().module_name(), a.src().conn_name(), a.src().tag(),
                           a.dst().module_name(), a.dst().conn_name(), a.dst().tag()) <
        std::make_tuple(b.src().module_name(), b.src().conn_name(), b.src().tag(),
                        b.dst().module_name(), b.dst().conn_name(), b.dst().tag());
  });

  DataCenterProto::ListRoutesResponse resp;
  for (const auto &route : tmp) {
    *resp.add_routes() = route;
  }
  return resp;
}

grpc::Status DataCenterCore::ReplaceRoutesConfig(const DataCenterProto::RoutesConfig &config) {
  std::unordered_map<StableEndpointKey, StableEndpointKeySet, StableEndpointKeyHash> next;
  for (const auto &route : config.routes()) {
    StableEndpointKey src;
    auto status = resolveEndpoint(route.src(), &src, nullptr);
    if (!status.ok()) {
      return status;
    }
    StableEndpointKey dst;
    status = resolveEndpoint(route.dst(), &dst, nullptr);
    if (!status.ok()) {
      return status;
    }
    status = validateEndpointAgainstConnTags(src);
    if (!status.ok()) {
      return status;
    }
    status = validateEndpointAgainstConnTags(dst);
    if (!status.ok()) {
      return status;
    }

    next[std::move(src)].emplace(std::move(dst));
  }

  if (routes_ != next) {
    routes_ = std::move(next);
    rebuildAgcPowerRoutes();
  }
  return grpc::Status::OK;
}

DataCenterProto::RoutesConfig DataCenterCore::DumpRoutesConfig() const {
  DataCenterProto::RoutesConfig config;
  DataCenterProto::ListRoutesRequest request;
  const auto resp = ListRoutes(request);
  for (const auto &route : resp.routes()) {
    *config.add_routes() = route;
  }
  return config;
}
}  // namespace DataCenter
