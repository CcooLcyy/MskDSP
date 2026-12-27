#pragma once

#include <grpcpp/support/status.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AgcWriteRegistry.h"
#include "DataCenter.pb.h"

namespace DataCenter {
class DataCenterCore {
public:
  grpc::Status GetOrCreateConnection(const DataCenterProto::GetOrCreateConnectionRequest &request, DataCenterProto::ConnectionInfo *out);
  grpc::Status RenameConnection(const DataCenterProto::RenameConnectionRequest &request, DataCenterProto::ConnectionInfo *out);
  grpc::Status DeleteConnection(const DataCenterProto::DeleteConnectionRequest &request);
  grpc::Status GetConnectionByKey(const DataCenterProto::ConnectionKey &key, DataCenterProto::ConnectionInfo *out) const;
  grpc::Status ReplaceConnectionsConfig(const DataCenterProto::ConnectionsConfig &config);
  DataCenterProto::ConnectionsConfig DumpConnectionsConfig() const;

  grpc::Status UpsertConnection(const DataCenterProto::UpsertConnectionRequest &request);
  DataCenterProto::ListConnectionsResponse ListConnections() const;
  // 调用方持有核心锁，复用排序索引并仅复制命中窗口内的行。
  grpc::Status QueryPage(const DataCenterProto::QueryPageRequest &request, DataCenterProto::QueryPageResponse *out);

  // 成功时通过 changed 报告注册表或路由是否变化，首次创建空表也算变化。
  grpc::Status UpsertConnTags(const DataCenterProto::UpsertConnTagsRequest &request, bool *changed = nullptr);
  grpc::Status GetConnTags(uint32_t connId, DataCenterProto::ConnTags *out) const;
  grpc::Status ReplaceConnTagsConfig(const DataCenterProto::ConnTagsConfig &config);
  DataCenterProto::ConnTagsConfig DumpConnTagsConfig() const;

  grpc::Status UpsertRoutes(const DataCenterProto::UpsertRoutesRequest &request);
  grpc::Status DeleteRoutes(const DataCenterProto::DeleteRoutesRequest &request);
  DataCenterProto::ListRoutesResponse ListRoutes(const DataCenterProto::ListRoutesRequest &request) const;
  grpc::Status ReplaceRoutesConfig(const DataCenterProto::RoutesConfig &config);
  DataCenterProto::RoutesConfig DumpRoutesConfig() const;

  grpc::Status Publish(const DataCenterProto::PublishRequest &request, std::vector<DataCenterProto::PointUpdate> *outUpdates);
  grpc::Status BatchPublish(const DataCenterProto::BatchPublishRequest &request, std::vector<DataCenterProto::PointUpdate> *outUpdates);
  // 调用方持有核心锁。订阅投递前丢弃已解除配对的命令，失效反馈只保留普通量测。
  bool PrepareAgcDelivery(DataCenterProto::PointUpdate &update) const;
  // 仅供上位机调节入口构造命令，不创建连接、标签或路由。
  static grpc::Status PrepareAgvcSetpoint(const DataCenterProto::AgvcSetpointRequest &request, DataCenterProto::ExecuteCommandRequest *out);
  // 调用方持有核心锁。连接稳定主键、编号、命令标签必须同时匹配。
  bool IsAgvcSetpointTargetCurrent(const DataCenterProto::Endpoint &dst) const;
  grpc::Status ResolveCommandRoute(const DataCenterProto::ExecuteCommandRequest &request, DataCenterProto::ExecuteCommandResponse *out);
  // 将命令源端点补全为稳定连接主键，供路由目标模块审计/匹配绑定。
  grpc::Status ResolveSourceEndpoint(const DataCenterProto::Endpoint &request,
                                     DataCenterProto::Endpoint *out) const;
  grpc::Status StoreAcceptedCommand(const DataCenterProto::ExecuteCommandRequest &request, const DataCenterProto::Endpoint &dst);

  grpc::Status GetLatest(const DataCenterProto::GetLatestRequest &request, DataCenterProto::GetLatestResponse *out) const;
  grpc::Status GetSourceLatest(const DataCenterProto::GetSourceLatestRequest &request, DataCenterProto::GetSourceLatestResponse *out) const;
  // 按视图下标复制当前缓存，无缓存的下标保留空位。由调用方保护核心锁。
  grpc::Status CopyVisiblePoints(uint32_t connId, bool destination, const std::vector<std::string> &tags,
                                 std::vector<DataCenterProto::VisiblePointChange> &points) const;
  DataCenterProto::ThroughputSnapshot GetThroughputSnapshot() const;

private:
  struct ConnKey {
    std::string moduleName;
    std::string connName;

    bool operator==(const ConnKey &other) const;
  };

  struct ConnKeyHash {
    size_t operator()(const ConnKey &key) const noexcept;
  };

  struct EndpointKey {
    uint32_t connId{};
    std::string tag;

    bool operator==(const EndpointKey &other) const;
  };

  struct EndpointKeyHash {
    size_t operator()(const EndpointKey &key) const noexcept;
  };

  struct StableEndpointKey {
    std::string moduleName;
    std::string connName;
    std::string tag;

    bool operator==(const StableEndpointKey &other) const;
  };

  struct StableEndpointKeyHash {
    size_t operator()(const StableEndpointKey &key) const noexcept;
  };

  using EndpointKeySet = std::unordered_set<EndpointKey, EndpointKeyHash>;
  using StableEndpointKeySet = std::unordered_set<StableEndpointKey, StableEndpointKeyHash>;

  struct AgcRoute {
    EndpointKey device;
    uint64_t revision{};
  };

  struct AgcMeasurementRoute {
    // 每个 AGC 量测端点只接受一个 RTU 来源。多源或非 RTU 来源保留空端点。
    AgcRoute source;
    EndpointKey command;
  };

  void rebuildAgcPowerRoutes();
  AgcRoute resolveAgcDispatch(const DataCenterProto::PointUpdate &command) const;
  bool matchesAgcDispatch(const DataCenterProto::PointUpdate &command) const;
  bool matchesAgcFeedback(const DataCenterProto::PointUpdate &sample) const;
  void cacheRoutedUpdate(DataCenterProto::PointUpdate &update);
  DataCenterProto::PointUpdate &monitorSlot(EndpointKey dst, const DataCenterProto::PointUpdate &update);

  static grpc::Status validateConnKey(const DataCenterProto::ConnectionKey &key);

  static grpc::Status validateEndpoint(uint32_t connId, const std::string &tag);
  grpc::Status validateEndpointAgainstConnTags(const StableEndpointKey &endpoint) const;
  grpc::Status resolveEndpoint(const DataCenterProto::Endpoint &endpoint, StableEndpointKey *out, uint32_t *resolvedConnId) const;
  bool tryResolveConnId(const StableEndpointKey &endpoint, uint32_t *outConnId) const;
  bool tryResolveConnKey(uint32_t connId, ConnKey *out) const;
  DataCenterProto::Endpoint dumpEndpoint(const StableEndpointKey &endpoint) const;
  void rewriteConnectionKeyReferences(const ConnKey &oldKey, const ConnKey &newKey);
  size_t pruneRoutesRejectedByConnTags(const ConnKey &key, const std::unordered_set<std::string> &allowedTags);

  static int64_t nowMs();

  struct ThroughputBucket {
    int64_t timestampMs{};
    uint64_t routedPoints{};
  };

  void recordRoutedUpdates(size_t count);

  std::unordered_map<uint32_t, DataCenterProto::ConnectionInfo> connections_;
  std::unordered_map<ConnKey, uint32_t, ConnKeyHash> connIdsByKey_;
  uint32_t nextConnId_{1};
  std::unordered_map<ConnKey, std::unordered_set<std::string>, ConnKeyHash> connTagsByKey_;
  std::unordered_map<StableEndpointKey, StableEndpointKeySet, StableEndpointKeyHash> routes_;
  std::unordered_map<EndpointKey, AgcRoute, EndpointKeyHash> agcCommandRoutes_;
  std::unordered_map<EndpointKey, AgcMeasurementRoute, EndpointKeyHash> agcMeasurementRoutes_;
  uint64_t agcRouteRevision_{0};
  mskdsp::agc::WriteRouteSource agcWriteRoutes_;
  std::unordered_map<EndpointKey, DataCenterProto::PointUpdate, EndpointKeyHash> latestByDst_;
  std::unordered_map<EndpointKey, DataCenterProto::SourcePointUpdate, EndpointKeyHash> latestBySrc_;
  // 路由和目的点索引只引用容器节点。重排哈希桶不移动节点，删除或替换节点后同步清空索引。
  struct PageIndex {
    uint64_t revision{};
    uint64_t monitorRevision{};
    std::vector<uint32_t> connectionIds;
    std::unordered_map<uint32_t, std::vector<std::string>> tags;
    std::vector<std::pair<const StableEndpointKey *, const StableEndpointKey *>> routes;
    std::vector<const DataCenterProto::PointUpdate *> updates;
    struct Filter {
      std::string key;
      uint32_t available{};
      std::vector<size_t> positions;
    };
    Filter routeFilter;
    Filter monitorFilter;
    void invalidateTopology() {
      ++revision;
      connectionIds.clear();
      tags.clear();
      routes.clear();
      updates.clear();
      routeFilter = {};
      monitorFilter = {};
    }
  } pages_;
  uint64_t sourceUpdateSequence_{0};
  int64_t processStartTimeMs_{nowMs()};
  std::deque<ThroughputBucket> throughputBuckets_;
};
}  // namespace DataCenter
