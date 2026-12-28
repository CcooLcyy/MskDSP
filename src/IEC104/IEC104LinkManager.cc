#include "IEC104LinkManager.h"

#include <algorithm>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/error_code.hpp>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AlarmService.h"
#include "IEC104LinkStore.h"
#include "IEC104PointTableStore.h"
#include "IEC104SoeStore.h"
#include "Logger.h"

namespace IEC104 {
namespace {
grpc::Status makeNotFound(const std::string &connName) {
  return grpc::Status(grpc::StatusCode::NOT_FOUND, std::format("未找到链路: {}", connName));
}

constexpr uint32_t kMaxAsduBytes = 249;
constexpr uint32_t kMinMeasuredValueAsduBytes = 21;
constexpr const char *kDefaultTimeSyncTag = "__time_sync__";
constexpr std::string_view kAlarmModuleName = "IEC104";

void closeLinkAlarms(std::string_view connName, mskdsp::alarm::EndReason reason) {
  using mskdsp::alarm::Kind;
  mskdsp::alarm::Close(kAlarmModuleName, connName, Kind::Iec104Interrupted, reason);
  mskdsp::alarm::Close(kAlarmModuleName, connName, Kind::Iec104ConnectTimeout, reason);
}

std::vector<std::string> buildDataCenterTags(const IEC104::PointTable &pointTable, const IEC104Proto::LinkConfig &config) {
  auto tags = pointTable.Tags();
  const auto timeSyncTag = config.time_sync_tag().empty() ? std::string(kDefaultTimeSyncTag) : config.time_sync_tag();
  if (!timeSyncTag.empty() && std::find(tags.begin(), tags.end(), timeSyncTag) == tags.end()) {
    tags.emplace_back(timeSyncTag);
    std::sort(tags.begin(), tags.end());
  }
  return tags;
}

bool renamePersistedLinkConfig(IEC104Proto::LinksConfig *config,
                               const std::string &oldConnName,
                               const std::string &newConnName) {
  if (config == nullptr) {
    return false;
  }
  for (auto &link : *config->mutable_links()) {
    if (link.config().conn_name() != oldConnName) {
      continue;
    }
    link.mutable_config()->set_conn_name(newConnName);
    return true;
  }
  return false;
}

void renamePersistedPointTableConfig(IEC104Proto::PointTablesConfig *config,
                                     const std::string &oldConnName,
                                     const std::string &newConnName) {
  if (config == nullptr) {
    return;
  }
  for (auto &table : *config->mutable_point_tables()) {
    if (table.conn_name() == oldConnName) {
      table.set_conn_name(newConnName);
      return;
    }
  }
}

// 摘除传输层回调：连接状态回调会反向获取 LinkManager::mu_，
// 因此凡是可能在持锁期间析构或替换传输层的位置，都必须先调用本函数。
void detachTransportCallbacks(TcpLink *transport) {
  if (transport == nullptr) {
    return;
  }
  transport->SetConnectionStateCallback(nullptr);
  transport->SetAlarmCallbacks({}, {});
  transport->SetPointValueCallback(nullptr);
  transport->SetInterrogationSnapshotProvider(nullptr);
  transport->SetSoeReplayProvider(nullptr);
  transport->SetActivationSnapshotProvider(nullptr);
  transport->SetSoeAcknowledgedCallback(nullptr);
  transport->SetTimeSyncCallback(nullptr);
  transport->SetCommandCallback(nullptr);
  transport->SetCommandExecutionModeCallback(nullptr);
}
}  // namespace

LinkManager::LinkManager(std::string moduleName, std::filesystem::path configDbPath) :
  dataCenter_(std::move(moduleName)) {
  if (configDbPath.empty()) {
    return;
  }

  linkStore_ = std::make_unique<IEC104LinkStore>(configDbPath);
  pointTableStore_ = std::make_unique<IEC104PointTableStore>(configDbPath);
  soeStore_ = std::make_unique<IEC104SoeStore>(std::move(configDbPath));
  loadPersistedConfig("构造阶段");
}

LinkManager::~LinkManager() {
  StopSimulationPeriodicReports();

  // 订阅线程通过 this 访问 dataCenter_，传输层回调也会持锁查表。
  // 默认成员析构会先释放客户端，必须趁两者都有效时在锁外回收全部链路。
  decltype(linksByName_) retiringLinks;
  {
    std::lock_guard lock(mu_);
    retiringLinks.swap(linksByName_);
  }
  if (!retiringLinks.empty()) {
    LOG_INFO("IEC104 管理器退出，在锁外回收链路: 链路数={}", retiringLinks.size());
    retiringLinks.clear();
  }
}

IEC104Proto::CommunicationModeStatus LinkManager::LinkRuntime::RetireModeStatus() {
  // 同时冻结旧传输层的计数，避免在锁外停止传输期间遗漏最后一次容错。
  return transport ? transport->RetireModeStatus() : modeHistory;
}

bool LinkManager::LinkRuntime::CancelServerBindRetry() {
  if (!serverBindRetrySince) {
    return false;
  }
  serverBindRetrySince.reset();
  serverBindRetryCancelled = true;
  lastError.clear();
  return true;
}

LinkManager::LinkRuntime::~LinkRuntime() {
  if (frameCapture) {
    frameCapture->Close();
  }
  // 三类订阅均可能阻塞在读取中，先全部取消。
  dcSubscribeThread.request_stop();
  dcTimeSyncThread.request_stop();
  dcCommandThread.request_stop();
  if (transport) {
    // 等待订阅退出前先停止接收旧链路的请求。只摘除 TcpLink 自身加锁的回调，
    // 避免在 IO 线程执行期间改写会话回调。传输对象本身保留到订阅线程退出。
    transport->SetConnectionStateCallback(nullptr);
    transport->SetAlarmCallbacks({}, {});
    transport->Stop();
  }
  for (auto *thread : {&dcSubscribeThread, &dcTimeSyncThread, &dcCommandThread}) {
    if (thread->joinable()) {
      thread->join();
    }
  }
  if (transport) {
    LOG_INFO("IEC104 链路已回收订阅和传输线程: conn_name={}", config.conn_name());
  }
}

LinkManager::SubscribeShutdown::~SubscribeShutdown() {
  // 此处位于锁外：调用方必须在获取 mu_ 之前声明本对象。
  if (thread.joinable()) {
    LOG_INFO("IEC104 停止订阅线程（锁外回收）: conn_name={}, 订阅类型={}", connName, kind);
    thread.request_stop();
    thread.join();
  }
  context.reset();
}

void LinkManager::setDataCenterServerAddress(std::string address) {
  dataCenter_.setServerAddress(std::move(address));
  bool needReload = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    needReload = persistenceEnabled() && linksByName_.empty() && reservedServerListenByName_.empty() && pendingCreateByName_.empty();
  }
  if (needReload) {
    loadPersistedConfig("设置 DataCenter 地址后重试");
  }
}

void LinkManager::setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub) {
  dataCenter_.setStub(std::move(stub));
  bool needReload = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    needReload = persistenceEnabled() && linksByName_.empty() && reservedServerListenByName_.empty() && pendingCreateByName_.empty();
  }
  if (needReload) {
    loadPersistedConfig("设置 DataCenter Stub 后重试");
  }
}

void LinkManager::LoadPersistedConfig() {
  bool canReload = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    canReload = persistenceEnabled();
  }
  if (canReload) {
    LOG_INFO("IEC104 模块启动阶段准备重新加载本地持久化配置，以最终恢复结果为准");
    loadPersistedConfig("模块启动阶段重试");
  } else {
    LOG_INFO("IEC104 模块启动阶段未启用本地持久化恢复，跳过重载");
  }
  TryAutoStartReadyLinks("模块启动后恢复检查");
}

grpc::Status LinkManager::validateConnName(const std::string &connName) {
  if (connName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::validateLinkConfig(const IEC104Proto::LinkConfig &config) {
  auto s = validateConnName(config.conn_name());
  if (!s.ok()) {
    return s;
  }
  if (config.role() != IEC104Proto::ROLE_SERVER && config.role() != IEC104Proto::ROLE_CLIENT) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role 不能为空");
  }
  if (!IEC104Proto::CommunicationMode_IsValid(config.communication_mode())) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "IEC104 通信模式无效");
  }
  if (config.station_role() != IEC104Proto::STATION_ROLE_UNSPECIFIED &&
      config.station_role() != IEC104Proto::STATION_ROLE_MASTER &&
      config.station_role() != IEC104Proto::STATION_ROLE_SLAVE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "station_role 非法");
  }
  if (config.role() == IEC104Proto::ROLE_SERVER) {
    if (config.local().port() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role=ROLE_SERVER 时 local.port 不能为空");
    }
    if (!config.remote().ip().empty()) {
      boost::system::error_code ec;
      (void)boost::asio::ip::make_address(config.remote().ip(), ec);
      if (ec) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            std::format("role=ROLE_SERVER 时 remote.ip 必须是合法 IP: {}", config.remote().ip()));
      }
    }
  }
  if (config.role() == IEC104Proto::ROLE_CLIENT) {
    if (config.remote().ip().empty() || config.remote().port() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role=ROLE_CLIENT 时 remote.ip/port 不能为空");
    }
  }
  if (config.ca() > 65535) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "ca 必须 <= 65535");
  }
  if (config.oa() > 255) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "oa 必须 <= 255");
  }
  if (config.point_max_asdu_bytes() > 0) {
    if (config.point_max_asdu_bytes() > kMaxAsduBytes) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "point_max_asdu_bytes 必须 <= 249");
    }
    if (config.point_max_asdu_bytes() < kMinMeasuredValueAsduBytes) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "point_max_asdu_bytes 必须 >= 21");
    }
  }
  return grpc::Status::OK;
}

IEC104Proto::StationRole LinkManager::normalizeStationRole(const IEC104Proto::LinkConfig &config) {
  if (config.station_role() != IEC104Proto::STATION_ROLE_UNSPECIFIED) {
    return config.station_role();
  }
  if (config.role() == IEC104Proto::ROLE_CLIENT) {
    return IEC104Proto::STATION_ROLE_MASTER;
  }
  if (config.role() == IEC104Proto::ROLE_SERVER) {
    return IEC104Proto::STATION_ROLE_SLAVE;
  }
  return IEC104Proto::STATION_ROLE_UNSPECIFIED;
}

bool LinkManager::isMasterStation(const IEC104Proto::LinkConfig &config) {
  return normalizeStationRole(config) == IEC104Proto::STATION_ROLE_MASTER;
}

bool LinkManager::isSlaveStation(const IEC104Proto::LinkConfig &config) {
  return normalizeStationRole(config) == IEC104Proto::STATION_ROLE_SLAVE;
}

const char *LinkManager::stationRoleToString(IEC104Proto::StationRole role) {
  switch (role) {
  case IEC104Proto::STATION_ROLE_MASTER:
    return "主站";
  case IEC104Proto::STATION_ROLE_SLAVE:
    return "从站";
  default:
    return "未指定";
  }
}

bool LinkManager::listenEndpointsConflict(const ListenEndpoint &a, const ListenEndpoint &b) {
  if (a.port != b.port) {
    return false;
  }
  if (a.any || b.any) {
    return true;
  }
  return a.ip == b.ip;
}

bool LinkManager::listenEndpointsEqual(const ListenEndpoint &a, const ListenEndpoint &b) {
  return a.any == b.any && a.port == b.port && a.ip == b.ip;
}

std::string LinkManager::listenEndpointToString(const ListenEndpoint &ep) {
  const auto ip = ep.any ? std::string("0.0.0.0") : (ep.ip.empty() ? std::string("0.0.0.0") : ep.ip);
  return std::format("{}:{}", ip, ep.port);
}

grpc::Status LinkManager::makeListenEndpoint(const IEC104Proto::Endpoint &local, ListenEndpoint *out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (local.port() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "local.port 不能为空");
  }
  if (local.port() > 65535) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "local.port 必须 <= 65535");
  }

  out->port = local.port();
  const auto &ip = local.ip();
  if (ip.empty() || ip == "0.0.0.0") {
    out->any = true;
    out->ip = "0.0.0.0";
    return grpc::Status::OK;
  }

  boost::system::error_code ec;
  auto addr = boost::asio::ip::make_address(ip, ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("local.ip 非法: {}", ip));
  }

  out->any = false;
  out->ip = addr.to_string();
  return grpc::Status::OK;
}

grpc::Status LinkManager::checkSystemListenAvailable(const ListenEndpoint &ep) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  asio::io_context io;
  tcp::acceptor acceptor(io);

  boost::system::error_code ec;
  tcp::endpoint endpoint;
  if (ep.any) {
    endpoint = tcp::endpoint(asio::ip::address_v4::any(), static_cast<uint16_t>(ep.port));
  } else {
    auto addr = asio::ip::make_address(ep.ip, ec);
    if (ec) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("local.ip 非法: {}", ep.ip));
    }
    endpoint = tcp::endpoint(addr, static_cast<uint16_t>(ep.port));
  }

  acceptor.open(endpoint.protocol(), ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 打开失败: {}", ec.message()));
  }
  acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 设置参数失败: {}", ec.message()));
  }
  acceptor.bind(endpoint, ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 绑定失败: {}", ec.message()));
  }
  acceptor.listen(tcp::acceptor::max_listen_connections, ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 监听失败: {}", ec.message()));
  }

  return grpc::Status::OK;
}

grpc::Status LinkManager::fillLinkInfoLocked(const LinkRuntime &link, IEC104Proto::LinkInfo *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  out->Clear();
  *out->mutable_config() = link.config;
  // 旧的落盘配置缺少此字段，回读时也要显式告知上位机实际使用的标准模式。
  out->mutable_config()->set_communication_mode(link.config.communication_mode());
  out->set_conn_id(link.connId);
  out->set_state(link.state);
  out->set_last_error(link.lastError);
  out->set_connection_state(link.connectionState);
  auto *mode = out->mutable_mode_status();
  *mode = link.transport ? link.transport->ModeStatus() : link.modeHistory;
  // 会话开始或结束时，连接回调可能还在等管理器锁。按同一份会话快照返回两项状态。
  if (mode->has_active_mode()) {
    out->set_connection_state(IEC104Proto::CONNECTION_STATE_CONNECTED);
  } else if (link.connectionState == IEC104Proto::CONNECTION_STATE_CONNECTED) {
    out->set_connection_state(IEC104Proto::CONNECTION_STATE_DISCONNECTED);
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::checkStartPreconditionsLocked(const LinkRuntime &link) const {
  if (link.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
  }
  const auto pointCount = link.pointTable.Tags().size();
  if (!link.pointTableConfigured || pointCount == 0) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路点表未就绪，当前规则要求链路非待删除且至少存在 1 条通过校验的点表记录后才启动连接功能");
  }
  return grpc::Status::OK;
}

void LinkManager::TryAutoStartReadyLinks(std::string_view trigger) {
  std::vector<std::string> connNames;
  {
    std::lock_guard<std::mutex> lock(mu_);
    connNames.reserve(linksByName_.size());
    for (const auto &[connName, link] : linksByName_) {
      if (link.state == IEC104Proto::LINK_STATE_STOPPED || link.state == IEC104Proto::LINK_STATE_RUNNING) {
        connNames.push_back(connName);
      }
    }
  }

  if (connNames.empty()) {
    LOG_INFO("IEC104 自动启动检查完成: 触发来源={}, 当前无可评估链路", trigger);
    return;
  }

  for (const auto &connName : connNames) {
    (void)startLink(connName, StartMode::Automatic, trigger);
  }
}

void LinkManager::RetryPendingServerBinds(std::stop_token stopToken) {
  std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> pending;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto &[connName, link] : linksByName_) {
      if (link.serverBindRetrySince) {
        pending.emplace_back(connName, *link.serverBindRetrySince);
      }
    }
  }
  for (const auto &[connName, retrySince] : pending) {
    if (stopToken.stop_requested()) {
      break;
    }
    (void)startLink(connName, StartMode::Retry, "服务端监听重试", retrySince);
  }
}

void LinkManager::CancelPendingServerBinds() {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto &[connName, link] : linksByName_) {
    if (link.serverBindRetrySince) {
      link.serverBindRetrySince.reset();
      link.lastError.clear();
      LOG_INFO("IEC104 模块停止，取消监听重试: conn_name={}", connName);
    }
  }
}

void LinkManager::loadPersistedConfig(std::string_view trigger) {
  if (!persistenceEnabled()) {
    return;
  }

  std::unique_lock snapshotLock(linkSnapshotMutex_);
  LOG_INFO("IEC104 开始加载本地持久化配置: 触发来源={}", trigger);

  IEC104Proto::LinksConfig linksConfig;
  auto status = linkStore_->Load(&linksConfig);
  if (!status.ok()) {
    LOG_ERROR("IEC104 加载本地链路配置失败: {}", status.error_message());
    return;
  }

  IEC104Proto::PointTablesConfig pointTablesConfig;
  status = pointTableStore_->Load(&pointTablesConfig);
  if (!status.ok()) {
    LOG_ERROR("IEC104 加载本地点表配置失败: {}", status.error_message());
    return;
  }
  LOG_INFO("IEC104 持久化配置载入摘要: 触发来源={}, 链路记录数={}, 点表记录数={}", trigger, linksConfig.links_size(), pointTablesConfig.point_tables_size());

  std::unordered_map<std::string, IEC104Proto::PointTable> pointTablesByConn;
  std::unordered_map<std::string, int> pointTableIndexByConn;
  pointTablesByConn.reserve(static_cast<size_t>(pointTablesConfig.point_tables_size()));
  pointTableIndexByConn.reserve(static_cast<size_t>(pointTablesConfig.point_tables_size()));
  std::vector<bool> keepPointTables(static_cast<size_t>(pointTablesConfig.point_tables_size()), true);
  for (int i = 0; i < pointTablesConfig.point_tables_size(); ++i) {
    const auto &table = pointTablesConfig.point_tables(i);
    pointTablesByConn.emplace(table.conn_name(), table);
    pointTableIndexByConn.emplace(table.conn_name(), i);
  }

  if (linksConfig.links_size() == 0) {
    if (!pointTablesByConn.empty()) {
      LOG_WARNING("IEC104 未找到链路持久化配置，但存在 {} 条点表持久化配置，准备清理孤立点表", pointTablesByConn.size());
      auto saveStatus = pointTableStore_->Save(IEC104Proto::PointTablesConfig());
      if (!saveStatus.ok()) {
        LOG_ERROR("IEC104 清理孤立点表持久化配置失败: {}", saveStatus.error_message());
      }
    } else {
      LOG_INFO("IEC104 未找到链路持久化配置");
    }
    return;
  }

  std::unordered_map<std::string, LinkRuntime> restoredLinks;
  std::unordered_map<std::string, ListenEndpoint> restoredServerListenByName;
  restoredLinks.reserve(static_cast<size_t>(linksConfig.links_size()));
  restoredServerListenByName.reserve(static_cast<size_t>(linksConfig.links_size()));
  std::unordered_map<std::string, uint32_t> updatedConnIds;
  updatedConnIds.reserve(static_cast<size_t>(linksConfig.links_size()));
  std::vector<bool> keepLinks(static_cast<size_t>(linksConfig.links_size()), true);
  bool needResaveLinks = false;
  bool needResavePointTables = false;
  size_t failedCount = 0;
  size_t dataCenterFailureCount = 0;

  auto removePointTableForConn = [&](const std::string &connName) {
    auto indexIt = pointTableIndexByConn.find(connName);
    if (indexIt != pointTableIndexByConn.end()) {
      const auto keepIndex = static_cast<size_t>(indexIt->second);
      if (keepPointTables[keepIndex]) {
        keepPointTables[keepIndex] = false;
        needResavePointTables = true;
      }
    }
    pointTablesByConn.erase(connName);
  };

  auto removeLinkRecord = [&](size_t index, const std::string &connName) {
    if (keepLinks[index]) {
      keepLinks[index] = false;
      needResaveLinks = true;
    }
    if (!connName.empty()) {
      removePointTableForConn(connName);
    }
  };

  for (int i = 0; i < linksConfig.links_size(); ++i) {
    const auto &persisted = linksConfig.links(i);
    if (!persisted.has_config()) {
      LOG_WARNING("IEC104 跳过空链路持久化记录");
      removeLinkRecord(static_cast<size_t>(i), "");
      continue;
    }

    auto normalized = persisted.config();
    if (normalized.time_sync_tag().empty()) {
      normalized.set_time_sync_tag(kDefaultTimeSyncTag);
    }
    if (normalized.station_role() == IEC104Proto::STATION_ROLE_UNSPECIFIED) {
      const auto stationRole = normalizeStationRole(normalized);
      if (stationRole != IEC104Proto::STATION_ROLE_UNSPECIFIED) {
        normalized.set_station_role(stationRole);
      }
    }
    const auto connName = normalized.conn_name();
    size_t persistedPointCount = 0;
    if (auto persistedTableIt = pointTablesByConn.find(connName); persistedTableIt != pointTablesByConn.end()) {
      persistedPointCount = static_cast<size_t>(persistedTableIt->second.points_size());
    }
    LOG_INFO("IEC104 开始恢复链路持久化记录: 触发来源={}, conn_name={}, 持久化conn_id={}, 待删除={}, 持久化点数={}", trigger, connName, persisted.conn_id(), persisted.pending_delete(), persistedPointCount);

    status = validateLinkConfig(normalized);
    if (!status.ok()) {
      ++failedCount;
      LOG_ERROR("IEC104 链路持久化配置非法，已跳过: conn_name={}, 原因={}", connName, status.error_message());
      removeLinkRecord(static_cast<size_t>(i), connName);
      continue;
    }

    ListenEndpoint listen;
    if (normalized.role() == IEC104Proto::ROLE_SERVER) {
      status = makeListenEndpoint(normalized.local(), &listen);
      if (!status.ok()) {
        ++failedCount;
        LOG_ERROR("IEC104 恢复链路时监听端点非法，已跳过: conn_name={}, 原因={}", connName, status.error_message());
        removeLinkRecord(static_cast<size_t>(i), connName);
        continue;
      }

    }

    DataCenterProto::ConnectionInfo connInfo;
    status = dataCenter_.GetOrCreateConnection(connName, &connInfo);
    if (!status.ok()) {
      ++failedCount;
      ++dataCenterFailureCount;
      LOG_ERROR("IEC104 恢复链路时获取 DataCenter 连接失败: 触发来源={}, conn_name={}, 原因={}, 本地点表点数={}", trigger, connName, status.error_message(), persistedPointCount);
      pointTablesByConn.erase(connName);
      continue;
    }
    if (connInfo.conn_id() == 0) {
      ++failedCount;
      LOG_ERROR("IEC104 恢复链路时 DataCenter 返回无效 conn_id，已跳过: 触发来源={}, conn_name={}, 本地点表点数={}", trigger, connName, persistedPointCount);
      pointTablesByConn.erase(connName);
      continue;
    }
    if (persisted.conn_id() != connInfo.conn_id()) {
      LOG_WARNING("IEC104 恢复链路时发现 conn_id 已变化: conn_name={}, 持久化conn_id={}, 当前conn_id={}", connName, persisted.conn_id(), connInfo.conn_id());
      updatedConnIds[connName] = connInfo.conn_id();
      needResaveLinks = true;
    }

    LinkRuntime runtime;
    runtime.config = normalized;
    runtime.soeReplayGeneration = persisted.soe_replay_generation();
    if (isSlaveStation(normalized) && normalized.soe_replay_enabled() && runtime.soeReplayGeneration == 0) {
      runtime.soeReplayGeneration = 1;
    }
    runtime.connId = connInfo.conn_id();
    runtime.frameCapture = std::make_shared<FrameCapture>(allFrameCapture_, runtime.connId, connName);
    runtime.state = persisted.pending_delete() ? IEC104Proto::LINK_STATE_PENDING_DELETE : IEC104Proto::LINK_STATE_STOPPED;
    runtime.lastError.clear();
    runtime.lastReportedByTag.clear();
    runtime.lastReportedSingleByTag.clear();

    size_t pointCount = 0;
    auto tableIt = pointTablesByConn.find(connName);
    if (tableIt != pointTablesByConn.end()) {
      PointTable pointTable;
      auto pointStatus = pointTable.Upsert(tableIt->second.points(), true);
      if (!pointStatus.ok()) {
        LOG_ERROR("IEC104 恢复点表失败，已忽略该点表: conn_name={}, 原因={}", connName, pointStatus.error_message());
        removePointTableForConn(connName);
      } else {
        runtime.pointTable = std::move(pointTable);
        runtime.pointTableConfigured = true;
        pointCount = static_cast<size_t>(tableIt->second.points_size());
        pointTablesByConn.erase(tableIt);
      }
    } else {
      LOG_WARNING("IEC104 恢复链路时未找到对应点表，链路将保持已停止等待后续补全: conn_name={}", connName);
    }

    auto tags = buildDataCenterTags(runtime.pointTable, runtime.config);
    auto syncStatus = dataCenter_.UpsertConnTags(runtime.connId, tags, true);
    if (!syncStatus.ok()) {
      LOG_ERROR("IEC104 恢复链路时同步 DataCenter 连接标签注册表失败: conn_name={}, conn_id={}, 原因={}", connName, runtime.connId, syncStatus.error_message());
    }

    if (normalized.role() == IEC104Proto::ROLE_SERVER) {
      restoredServerListenByName[connName] = listen;
    }
    restoredLinks[connName] = std::move(runtime);
    LOG_INFO("IEC104 已恢复链路配置: conn_name={}, conn_id={}, 点数={}, 状态={}", connName, connInfo.conn_id(), pointCount, persisted.pending_delete() ? "待删除" : "已停止");
  }

  for (const auto &[connName, _] : pointTablesByConn) {
    auto tableIt = pointTablesByConn.find(connName);
    const size_t pointCount = tableIt == pointTablesByConn.end() ? 0u : static_cast<size_t>(tableIt->second.points_size());
    LOG_WARNING("IEC104 点表持久化配置未找到对应链路，已忽略: conn_name={}", connName);
    LOG_WARNING("IEC104 点表持久化配置未进入本次恢复快照: 触发来源={}, conn_name={}, 点数={}", trigger, connName, pointCount);
    auto indexIt = pointTableIndexByConn.find(connName);
    if (indexIt != pointTableIndexByConn.end()) {
      const auto keepIndex = static_cast<size_t>(indexIt->second);
      if (keepPointTables[keepIndex]) {
        keepPointTables[keepIndex] = false;
        needResavePointTables = true;
      }
    }
  }

  const auto restoredCount = restoredLinks.size();
  // 旧链路必须在锁外回收：LinkRuntime 析构会停止传输层与订阅线程，期间可能反向回调
  // LinkManager 并获取 mu_；若在持锁期间析构，同一线程重入非递归互斥量会永久死锁。
  std::unordered_map<std::string, LinkRuntime> replacedLinks;
  std::unordered_map<std::string, ListenEndpoint> replacedServerListenByName;
  {
    std::lock_guard<std::mutex> lock(mu_);
    // 模块启动阶段重载可能与人工操作交错。保留当次运行期间已取消的监听重试。
    for (auto &[connName, link] : restoredLinks) {
      const auto previous = linksByName_.find(connName);
      if (previous != linksByName_.end()) {
        link.serverBindRetryCancelled = previous->second.serverBindRetryCancelled;
        if (previous->second.connId == link.connId) {
          link.modeHistory = previous->second.RetireModeStatus();
        }
      }
    }
    // 用 swap 摘出旧表：保证锁内不发生任何链路析构。
    replacedLinks.swap(linksByName_);
    replacedServerListenByName.swap(reservedServerListenByName_);
    linksByName_ = std::move(restoredLinks);
    reservedServerListenByName_ = std::move(restoredServerListenByName);
    pendingCreateByName_.clear();
  }
  if (!replacedLinks.empty() || !replacedServerListenByName.empty()) {
    LOG_INFO("IEC104 重载配置替换旧链路运行态，旧链路将在锁外回收: 触发来源={}, 旧链路数={}, 旧监听端点数={}",
             trigger,
             replacedLinks.size(),
             replacedServerListenByName.size());
  }
  replacedLinks.clear();
  replacedServerListenByName.clear();

  // 仅回写已确认需要修正/清理的记录；DataCenter 瞬时失败的链路保留原持久化内容，留待下次恢复重试。
  if (needResaveLinks) {
    IEC104Proto::LinksConfig linksToPersist;
    for (int i = 0; i < linksConfig.links_size(); ++i) {
      if (!keepLinks[static_cast<size_t>(i)]) {
        continue;
      }
      auto *item = linksToPersist.add_links();
      *item = linksConfig.links(i);
      if (item->has_config()) {
        auto connIt = updatedConnIds.find(item->config().conn_name());
        if (connIt != updatedConnIds.end()) {
          item->set_conn_id(connIt->second);
        }
      }
    }
    LOG_WARNING("IEC104 本次恢复将回写链路持久化配置: 触发来源={}, 回写链路记录数={}", trigger, linksToPersist.links_size());
    auto saveStatus = linkStore_->Save(linksToPersist);
    if (!saveStatus.ok()) {
      LOG_ERROR("IEC104 回写链路持久化配置失败: {}", saveStatus.error_message());
    }
  }

  if (needResavePointTables) {
    IEC104Proto::PointTablesConfig pointTablesToPersist;
    for (int i = 0; i < pointTablesConfig.point_tables_size(); ++i) {
      if (!keepPointTables[static_cast<size_t>(i)]) {
        continue;
      }
      *pointTablesToPersist.add_point_tables() = pointTablesConfig.point_tables(i);
    }
    LOG_WARNING("IEC104 本次恢复将回写点表持久化配置: 触发来源={}, 回写点表记录数={}", trigger, pointTablesToPersist.point_tables_size());
    auto saveStatus = pointTableStore_->Save(pointTablesToPersist);
    if (!saveStatus.ok()) {
      LOG_ERROR("IEC104 回写点表持久化配置失败: {}", saveStatus.error_message());
    }
  }

  LOG_INFO("IEC104 本地持久化配置加载完成: 触发来源={}, 恢复成功={}, 恢复失败={}, DataCenter失败={}, 当前内存链路数={}", trigger, restoredCount, failedCount, dataCenterFailureCount, restoredCount);
  TryAutoStartReadyLinks(trigger);
}

grpc::Status LinkManager::saveLinksLocked() {
  if (!persistenceEnabled()) {
    return grpc::Status::OK;
  }
  auto config = dumpLinksConfigLocked();
  auto status = linkStore_->Save(config);
  if (!status.ok()) {
    LOG_ERROR("IEC104 本地链路配置落盘失败: {}", status.error_message());
  }
  return status;
}

grpc::Status LinkManager::saveLinkConfigLocked(LinkRuntime &link, const IEC104Proto::LinkConfig &config) {
  const bool wasReplayEnabled = isSlaveStation(link.config) && link.config.soe_replay_enabled();
  const bool replayEnabled = isSlaveStation(config) && config.soe_replay_enabled();
  const auto previousConfig = link.config;
  const auto previousGeneration = link.soeReplayGeneration;
  if (replayEnabled && !wasReplayEnabled) {
    if (previousGeneration >= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "SOE 补传批次已耗尽");
    }
    ++link.soeReplayGeneration;
  }
  link.config = config;
  // 旧上位机更新其他参数时不携带通信模式，保留已保存的选择。显式传 0 则恢复标准模式。
  if (!config.has_communication_mode() && previousConfig.has_communication_mode()) {
    link.config.set_communication_mode(previousConfig.communication_mode());
  }
  const auto status = saveLinksLocked();
  if (!status.ok()) {
    link.config = previousConfig;
    link.soeReplayGeneration = previousGeneration;
    return status;
  }
  if (wasReplayEnabled != replayEnabled) {
    LOG_INFO("IEC104 更新 SOE 重连补传: conn_name={}, 开启={}, 批次={}",
             config.conn_name(), replayEnabled, link.soeReplayGeneration);
  }
  if (link.config.communication_mode() != previousConfig.communication_mode()) {
    LOG_INFO("IEC104 通信模式已保存: conn_name={}, 模式={}", config.conn_name(),
             link.config.communication_mode() == IEC104Proto::COMMUNICATION_MODE_COMPATIBLE ? "兼容模式" : "标准模式");
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::savePointTablesLocked() {
  if (!persistenceEnabled()) {
    return grpc::Status::OK;
  }
  auto config = dumpPointTablesConfigLocked();
  auto status = pointTableStore_->Save(config);
  if (!status.ok()) {
    LOG_ERROR("IEC104 本地点表配置落盘失败: {}", status.error_message());
  }
  return status;
}

IEC104Proto::LinksConfig LinkManager::dumpLinksConfigLocked() const {
  IEC104Proto::LinksConfig config;
  for (const auto &[_, link] : linksByName_) {
    auto *item = config.add_links();
    *item->mutable_config() = link.config;
    item->set_conn_id(link.connId);
    item->set_pending_delete(link.state == IEC104Proto::LINK_STATE_PENDING_DELETE);
    item->set_soe_replay_generation(link.soeReplayGeneration);
  }
  return config;
}

IEC104Proto::PointTablesConfig LinkManager::dumpPointTablesConfigLocked() const {
  IEC104Proto::PointTablesConfig config;
  for (const auto &[connName, link] : linksByName_) {
    if (!link.pointTableConfigured) {
      continue;
    }
    auto *table = config.add_point_tables();
    link.pointTable.ToProto(connName, table);
  }
  return config;
}

bool LinkManager::persistenceEnabled() const {
  return linkStore_ != nullptr && pointTableStore_ != nullptr && soeStore_ != nullptr;
}

grpc::Status LinkManager::UpsertLink(const IEC104Proto::UpsertLinkRequest &request, IEC104Proto::LinkInfo *out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  IEC104Proto::LinkConfig config = request.config();
  if (config.time_sync_tag().empty()) {
    config.set_time_sync_tag(kDefaultTimeSyncTag);
  }
  auto status = validateLinkConfig(config);
  if (!status.ok()) {
    return status;
  }
  if (config.station_role() == IEC104Proto::STATION_ROLE_UNSPECIFIED) {
    const auto stationRole = normalizeStationRole(config);
    if (stationRole != IEC104Proto::STATION_ROLE_UNSPECIFIED) {
      config.set_station_role(stationRole);
      LOG_INFO("IEC104 未指定站点角色，已按传输角色默认: conn_name={}, station_role={}", config.conn_name(), stationRoleToString(stationRole));
    }
  }
  const auto connName = config.conn_name();
  const bool isServer = (config.role() == IEC104Proto::ROLE_SERVER);
  ListenEndpoint desiredListen;
  bool updated = false;
  if (isServer) {
    status = makeListenEndpoint(config.local(), &desiredListen);
    if (!status.ok()) {
      return status;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it != linksByName_.end()) {
      if (request.create_only()) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }
      if (it->second.state == IEC104Proto::LINK_STATE_RUNNING) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新配置前请先停止链路");
      }
      if (it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
      }

      const bool wasServer = (it->second.config.role() == IEC104Proto::ROLE_SERVER);
      status = saveLinkConfigLocked(it->second, config);
      if (!status.ok()) {
        LOG_ERROR("IEC104 更新链路配置落盘失败: conn_name={}, 原因={}", connName, status.error_message());
        return status;
      }
      if (isServer) {
        reservedServerListenByName_[connName] = desiredListen;
        LOG_INFO("IEC104 服务端监听端点配置已保存，实际可用性检查延后到启动阶段: conn_name={}, 监听={}", connName, listenEndpointToString(desiredListen));
      } else if (wasServer) {
        reservedServerListenByName_.erase(connName);
      }

      it->second.connectionState = IEC104Proto::CONNECTION_STATE_DISCONNECTED;
      it->second.CancelServerBindRetry();
      it->second.lastError.clear();
      status = fillLinkInfoLocked(it->second, out);
      if (!status.ok()) {
        return status;
      }
      updated = true;
    } else {
      if (pendingCreateByName_.contains(connName) || reservedServerListenByName_.contains(connName)) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }

      if (isServer) {
        // 仅记录配置端点；实际监听可用性在 StartLink 时检查。
        reservedServerListenByName_[connName] = desiredListen;
        LOG_INFO("IEC104 服务端监听端点配置已保存，实际可用性检查延后到启动阶段: conn_name={}, 监听={}", connName, listenEndpointToString(desiredListen));
      }
      pendingCreateByName_.emplace(connName);
    }
  }

  if (updated) {
    LOG_INFO("IEC104 链路配置更新成功，当前不会自动启动链路连接功能，等待显式调用 StartLink: conn_name={}", connName);
    return grpc::Status::OK;
  }

  auto rollbackPendingCreate = [this, &connName, isServer]() {
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(connName);
    if (isServer) {
      reservedServerListenByName_.erase(connName);
    }
  };

  if (request.create_only()) {
    bool exists = false;
    status = dataCenter_.ConnectionExists(connName, &exists);
    if (!status.ok()) {
      rollbackPendingCreate();
      return status;
    }
    if (exists) {
      rollbackPendingCreate();
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
  }

  DataCenterProto::ConnectionInfo connInfo;
  status = dataCenter_.GetOrCreateConnection(connName, &connInfo);
  if (!status.ok()) {
    rollbackPendingCreate();
    return status;
  }
  if (connInfo.conn_id() == 0) {
    rollbackPendingCreate();
    return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回 conn_id=0");
  }

  bool createdNow = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(connName);
    auto [it, inserted] = linksByName_.try_emplace(connName);
    createdNow = inserted;
    if (!inserted) {
      // 另一个 UpsertLink 与此请求并发并已创建链路。
      if (request.create_only()) {
        if (isServer && it->second.config.role() != IEC104Proto::ROLE_SERVER) {
          reservedServerListenByName_.erase(connName);
        }
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }
      if (it->second.state == IEC104Proto::LINK_STATE_RUNNING) {
        if (isServer && it->second.config.role() != IEC104Proto::ROLE_SERVER) {
          reservedServerListenByName_.erase(connName);
        }
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新配置前请先停止链路");
      }
      if (it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
        if (isServer && it->second.config.role() != IEC104Proto::ROLE_SERVER) {
          reservedServerListenByName_.erase(connName);
        }
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
      }

      status = saveLinkConfigLocked(it->second, config);
      if (!status.ok()) {
        LOG_ERROR("IEC104 更新链路配置落盘失败: conn_name={}, 原因={}", connName, status.error_message());
        return status;
      }
      it->second.connectionState = IEC104Proto::CONNECTION_STATE_DISCONNECTED;
      it->second.CancelServerBindRetry();
      it->second.lastError.clear();
      if (isServer) {
        reservedServerListenByName_[connName] = desiredListen;
      } else {
        reservedServerListenByName_.erase(connName);
      }
      status = fillLinkInfoLocked(it->second, out);
      if (!status.ok()) {
        return status;
      }
    } else {
      it->second.connId = connInfo.conn_id();
      it->second.frameCapture = std::make_shared<FrameCapture>(allFrameCapture_, it->second.connId, connName);
      it->second.state = IEC104Proto::LINK_STATE_STOPPED;
      it->second.connectionState = IEC104Proto::CONNECTION_STATE_DISCONNECTED;
      it->second.lastError.clear();
      status = saveLinkConfigLocked(it->second, config);
      if (!status.ok()) {
        linksByName_.erase(it);
        reservedServerListenByName_.erase(connName);
        LOG_ERROR("IEC104 创建链路配置落盘失败: conn_name={}, 原因={}", connName, status.error_message());
        return status;
      }
      status = fillLinkInfoLocked(it->second, out);
      if (!status.ok()) {
        return status;
      }
    }
  }
  LOG_INFO("IEC104 链路配置{}成功，当前不会自动启动链路连接功能，等待显式调用 StartLink: conn_name={}",
           createdNow ? "创建" : "更新",
           connName);
  return grpc::Status::OK;
}

grpc::Status LinkManager::RenameLink(const std::string &oldConnName,
                                     const std::string &newConnName,
                                     IEC104Proto::LinkInfo *out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  auto status = validateConnName(oldConnName);
  if (!status.ok()) {
    return status;
  }
  status = validateConnName(newConnName);
  if (!status.ok()) {
    return status;
  }

  std::unique_lock snapshotLock(linkSnapshotMutex_);
  uint32_t expectedConnId = 0;
  bool reservedRenameName = false;
  IEC104Proto::LinksConfig linksConfig;
  IEC104Proto::PointTablesConfig pointTablesConfig;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(oldConnName);
    if (it == linksByName_.end()) {
      return makeNotFound(oldConnName);
    }
    if (oldConnName == newConnName) {
      return fillLinkInfoLocked(it->second, out);
    }
    if (pendingCreateByName_.contains(oldConnName)) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路正在改名");
    }
    if (linksByName_.contains(newConnName) ||
        pendingCreateByName_.contains(newConnName) ||
        reservedServerListenByName_.contains(newConnName)) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
    if (it->second.state == IEC104Proto::LINK_STATE_RUNNING) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新配置前请先停止链路");
    }
    if (it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
    }

    if (it->second.CancelServerBindRetry()) {
      LOG_INFO("IEC104 链路改名，取消监听重试: conn_name={}", oldConnName);
    }
    // 改名期间禁止用旧名称启动传输，避免旧回调在告警来源迁移后重新创建旧来源。
    pendingCreateByName_.insert(oldConnName);
    pendingCreateByName_.insert(newConnName);
    reservedRenameName = true;
    expectedConnId = it->second.connId;
    linksConfig = dumpLinksConfigLocked();
    pointTablesConfig = dumpPointTablesConfigLocked();
  }

  auto releaseRenameReservation = [this, &oldConnName, &newConnName, &reservedRenameName]() {
    if (!reservedRenameName) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(oldConnName);
    pendingCreateByName_.erase(newConnName);
    reservedRenameName = false;
  };

  if (!renamePersistedLinkConfig(&linksConfig, oldConnName, newConnName)) {
    releaseRenameReservation();
    return grpc::Status(grpc::StatusCode::INTERNAL, "本地链路配置快照缺少待改名连接");
  }
  renamePersistedPointTableConfig(&pointTablesConfig, oldConnName, newConnName);

  DataCenterProto::ConnectionInfo connInfo;
  status = dataCenter_.RenameConnection(oldConnName, newConnName, &connInfo);
  if (!status.ok() && status.error_code() == grpc::StatusCode::NOT_FOUND) {
    bool oldExists = false;
    bool newExists = false;
    auto existsStatus = dataCenter_.ConnectionExists(oldConnName, &oldExists);
    if (!existsStatus.ok()) {
      releaseRenameReservation();
      return existsStatus;
    }
    existsStatus = dataCenter_.ConnectionExists(newConnName, &newExists);
    if (!existsStatus.ok()) {
      releaseRenameReservation();
      return existsStatus;
    }
    if (!oldExists && newExists) {
      auto getStatus = dataCenter_.GetOrCreateConnection(newConnName, &connInfo);
      if (!getStatus.ok()) {
        releaseRenameReservation();
        return getStatus;
      }
      if (connInfo.conn_id() != expectedConnId) {
        releaseRenameReservation();
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }
      LOG_WARNING("IEC104 检测到 DataCenter 连接已提前完成改名，继续收敛本地配置: old_conn_name={}, new_conn_name={}, conn_id={}",
                  oldConnName,
                  newConnName,
                  connInfo.conn_id());
      status = grpc::Status::OK;
    }
  }
  if (!status.ok()) {
    releaseRenameReservation();
    return status;
  }
  if (connInfo.conn_id() == 0) {
    releaseRenameReservation();
    return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回 conn_id=0");
  }
  if (connInfo.conn_id() != expectedConnId) {
    releaseRenameReservation();
    return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回的 conn_id 与本地链路不一致");
  }

  if (persistenceEnabled()) {
    status = linkStore_->Save(linksConfig);
    if (!status.ok()) {
      LOG_ERROR("IEC104 改名链路配置落盘失败: old_conn_name={}, new_conn_name={}, 原因={}",
                oldConnName,
                newConnName,
                status.error_message());
      releaseRenameReservation();
      return status;
    }
    status = pointTableStore_->Save(pointTablesConfig);
    if (!status.ok()) {
      LOG_ERROR("IEC104 改名点表配置落盘失败: old_conn_name={}, new_conn_name={}, 原因={}",
                oldConnName,
                newConnName,
                status.error_message());
      releaseRenameReservation();
      return status;
    }
    status = soeStore_->RenameConnection(oldConnName, newConnName);
    if (!status.ok()) {
      LOG_ERROR("IEC104 改名 SOE 历史失败: old_conn_name={}, new_conn_name={}, 原因={}",
                oldConnName,
                newConnName,
                status.error_message());
      releaseRenameReservation();
      return status;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(oldConnName);
    pendingCreateByName_.erase(newConnName);
    reservedRenameName = false;

    auto oldIt = linksByName_.find(oldConnName);
    if (oldIt == linksByName_.end()) {
      auto newIt = linksByName_.find(newConnName);
      if (newIt == linksByName_.end()) {
        return makeNotFound(oldConnName);
      }
      return fillLinkInfoLocked(newIt->second, out);
    }
    if (linksByName_.contains(newConnName)) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }

    auto newFrameCapture = std::make_shared<FrameCapture>(allFrameCapture_, connInfo.conn_id(), newConnName);
    auto linkNode = linksByName_.extract(oldConnName);
    linkNode.key() = newConnName;
    linkNode.mapped().config.set_conn_name(newConnName);
    linkNode.mapped().connId = connInfo.conn_id();
    auto insertResult = linksByName_.insert(std::move(linkNode));
    if (!insertResult.inserted) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
    insertResult.position->second.frameCapture->Close();
    insertResult.position->second.frameCapture = std::move(newFrameCapture);

    auto listenNode = reservedServerListenByName_.extract(oldConnName);
    if (!listenNode.empty()) {
      listenNode.key() = newConnName;
      reservedServerListenByName_.insert(std::move(listenNode));
    }
    status = fillLinkInfoLocked(insertResult.position->second, out);
    if (!status.ok()) {
      return status;
    }
    mskdsp::alarm::RenameSource(kAlarmModuleName, oldConnName, newConnName);
  }

  LOG_INFO("IEC104 链路改名成功: old_conn_name={}, new_conn_name={}, conn_id={}",
           oldConnName,
           newConnName,
           connInfo.conn_id());
  return grpc::Status::OK;
}

grpc::Status LinkManager::SetCommunicationMode(const IEC104Proto::SetCommunicationModeRequest &request,
                                               IEC104Proto::LinkInfo *out) {
  const auto &connName = request.conn_name();
  const auto validName = validateConnName(connName);
  if (!validName.ok()) {
    return validName;
  }
  if (!out || !request.conn_id() || !request.has_mode() || !request.has_expected_configured_mode() ||
      !IEC104Proto::CommunicationMode_IsValid(request.mode()) ||
      !IEC104Proto::CommunicationMode_IsValid(request.expected_configured_mode())) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请提供有效的连接编号、原配置模式及目标通信模式");
  }

  std::shared_lock snapshotLock(linkSnapshotMutex_, std::try_to_lock);
  if (!snapshotLock.owns_lock()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "连接配置正在重载或改名，请刷新后重试");
  }
  std::lock_guard lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  auto &link = it->second;
  if (link.state == IEC104Proto::LINK_STATE_PENDING_DELETE || pendingCreateByName_.contains(connName)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路正在改名或待删除，不能切换通信模式");
  }
  if (link.connId != request.conn_id() || link.config.communication_mode() != request.expected_configured_mode()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路身份或配置模式已变化，请刷新后重新操作");
  }

  // 配置库确认成功后再更新人工配置和会话。失败时两者都保持原值。
  if (persistenceEnabled()) {
    const auto status = linkStore_->UpdateCommunicationMode(request);
    if (!status.ok()) {
      return status;
    }
  }
  link.config.set_communication_mode(request.mode());
  // 从自动兼容切回标准时，人工配置可能已经是标准，仍须通知当前会话。
  IEC104Proto::CommunicationModeStatus previous;
  if (link.transport) {
    previous = link.transport->ApplyConfiguredMode(request.mode());
  }
  const auto modeName = [](IEC104Proto::CommunicationMode mode) {
    return mode == IEC104Proto::COMMUNICATION_MODE_COMPATIBLE ? "兼容" : "标准";
  };
  if (previous.has_active_mode()) {
    LOG_INFO("IEC104 人工设置通信模式成功: conn_name={}, conn_id={}, 原配置={}, 原实际={}（{}）, 新配置及实际={}（人工）",
             connName, link.connId, modeName(request.expected_configured_mode()), modeName(previous.active_mode()),
             previous.automatic() ? "自动" : "人工", modeName(request.mode()));
  } else {
    LOG_INFO("IEC104 人工保存通信模式成功: conn_name={}, conn_id={}, 原配置={}, 新配置={}, 当前无 TCP 会话，下次连接生效",
             connName, link.connId, modeName(request.expected_configured_mode()), modeName(request.mode()));
  }
  return fillLinkInfoLocked(link, out);
}

grpc::Status LinkManager::GetLink(const std::string &connName, IEC104Proto::LinkInfo *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  return fillLinkInfoLocked(it->second, out);
}

grpc::Status LinkManager::GetFrameCapture(const std::string &connName, std::shared_ptr<FrameCapture>& out) const {
  const auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard lock(mu_);
  const auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  out = it->second.frameCapture;
  return grpc::Status::OK;
}

grpc::Status LinkManager::ListLinks(IEC104Proto::ListLinksResponse *out, bool countOnly) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::lock_guard<std::mutex> lock(mu_);
  out->Clear();
  out->set_supports_communication_mode(true);
  out->set_supports_online_mode_switch(true);
  if (countOnly) {
    out->set_total_links(linksByName_.size());
    return grpc::Status::OK;
  }
  for (const auto &[_, link] : linksByName_) {
    auto *elem = out->add_links();
    fillLinkInfoLocked(link, elem);
  }
  return grpc::Status::OK;
}

void LinkManager::configureTransportCallbacksLocked(const std::string &connName, LinkRuntime *link) {
  if (link == nullptr || !link->transport) {
    return;
  }
  link->transport->SetConnectionStateCallback([this, connName, source = link->transport.get()](IEC104Proto::ConnectionState state) {
    handleTransportConnectionState(connName, source, state);
  });
  if (isMasterStation(link->config)) {
    link->transport->SetPointValueCallback([this, connName](const PointValue &pv) {
      (void)handleClientPointValue(connName, pv);
    });
  }
  if (isSlaveStation(link->config)) {
    link->transport->SetInterrogationSnapshotProvider([this, connName]() { return buildInterrogationSnapshot(connName); });
    link->transport->SetActivationSnapshotProvider([this, connName]() { return buildActivationSnapshot(connName); });
    if (soeStore_ && link->config.soe_replay_enabled() && link->soeReplayGeneration != 0) {
      link->transport->SetSoeReplayProvider([this, connName, generation = link->soeReplayGeneration,
                                             transport = link->transport.get()]() {
        std::vector<SoeRecord> records;
        auto status = soeStore_->LoadReplayable(connName, generation, &records);
        if (!status.ok()) {
          LOG_ERROR("IEC104 加载待补传 SOE 失败: conn_name={}, 批次={}, 原因={}",
                    connName, generation, status.error_message());
          return std::vector<SoeEvent>{};
        }

        std::vector<SoeEvent> events;
        events.reserve(records.size());
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = linksByName_.find(connName);
        if (it == linksByName_.end() || it->second.transport.get() != transport ||
            !it->second.config.soe_replay_enabled() ||
            it->second.soeReplayGeneration != generation) {
          return events;
        }
        for (const auto &record : records) {
          const auto point = it->second.pointTable.FindByIoa(record.ioa);
          if (!point || !point->soeEnabled || point->fixedValueEnabled) {
            LOG_DEBUG("IEC104 当前点位不参与 SOE 补传，保留历史: conn_name={}, ioa={}, event_seq={}",
                      connName, record.ioa, record.eventSequence);
            continue;
          }
          SoeEvent event;
          event.eventSequence = record.eventSequence;
          event.value.ioa = record.ioa;
          event.value.type = IEC104Proto::POINT_TYPE_SINGLE;
          event.value.boolValue = record.state;
          event.value.quality = record.quality;
          event.value.tsMs = record.tsMs;
          events.push_back(event);
        }
        return events;
      });
    }
    if (soeStore_) {
      link->transport->SetSoeAcknowledgedCallback([this, connName](const std::vector<uint64_t> &sequences) {
        size_t updatedCount = 0;
        auto status = soeStore_->MarkAcknowledged(connName, sequences, &updatedCount);
        if (!status.ok()) {
          LOG_ERROR("IEC104 SOE 确认状态落盘失败: conn_name={}, 请求条数={}, 原因={}",
                    connName,
                    sequences.size(),
                    status.error_message());
          return;
        }
        LOG_DEBUG("IEC104 SOE 确认完成: conn_name={}, 请求条数={}, 更新条数={}",
                  connName,
                  sequences.size(),
                  updatedCount);
      });
    }
  }
  link->transport->SetTimeSyncCallback([this, connName](int64_t tsMs) {
    return handleTimeSyncCommand(connName, tsMs).ok();
  });
  link->transport->SetCommandCallback([this, connName](const CommandValue &cv) {
    return handleCommandValue(connName, cv);
  });
  link->transport->SetCommandExecutionModeCallback(
      [this, connName](uint32_t ioa) -> std::optional<IEC104Proto::CommandExecutionMode> {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = linksByName_.find(connName);
        if (it == linksByName_.end()) {
          return std::nullopt;
        }
        auto point = it->second.pointTable.FindByIoa(ioa);
        if (!point) {
          return std::nullopt;
        }
        return point->commandExecutionMode;
      });
}

void LinkManager::handleTransportConnectionState(const std::string &connName, const TcpLink *source,
                                                  IEC104Proto::ConnectionState state) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    LOG_DEBUG("IEC104 忽略不存在链路的连接状态回调: conn_name={}, 状态={}",
              connName,
              state == IEC104Proto::CONNECTION_STATE_CONNECTED ? "已连接" :
                  state == IEC104Proto::CONNECTION_STATE_CONNECTING ? "连接中" : "已断开");
    return;
  }
  if (it->second.transport.get() != source) {
    LOG_DEBUG("IEC104 忽略已停止或已替换链路的连接状态回调: conn_name={}", connName);
    return;
  }
  if (it->second.connectionState == state) {
    return;
  }
  it->second.connectionState = state;
  LOG_INFO("IEC104 链路连接状态更新: conn_name={}, 状态={}",
           connName,
           state == IEC104Proto::CONNECTION_STATE_CONNECTED ? "已连接" :
               state == IEC104Proto::CONNECTION_STATE_CONNECTING ? "连接中" : "已断开");
}

grpc::Status LinkManager::StartLink(const std::string &connName) {
  return startLink(connName, StartMode::Manual);
}

grpc::Status LinkManager::startLink(const std::string &connName, StartMode mode, std::string_view trigger,
                                    std::optional<std::chrono::steady_clock::time_point> retrySince) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  // 必须在获取 mu_ 之前声明：其析构（此时锁已释放）才执行 request_stop() + join()，
  // 避免持锁 join 订阅线程造成死锁；同时保证被 join 的线程使用的 transport 仍然存活。
  // staleTransport 承载替换下来的旧传输层，failedTransport 承载启动失败的新传输层，
  // 两者都在此处声明、在锁外析构，避免持锁销毁传输层。
  std::unique_ptr<TcpLink> staleTransport;
  std::unique_ptr<TcpLink> failedTransport;
  SubscribeShutdown staleDataCenterSubscribe;
  SubscribeShutdown staleTimeSyncSubscribe;
  SubscribeShutdown staleCommandSubscribe;

  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  if (pendingCreateByName_.contains(connName)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路正在改名");
  }
  auto &link = it->second;
  // 重试名单在锁外遍历。真正启动前在锁内再次检查，避免重新启动已取消重试的链路。
  if (mode == StartMode::Retry && (!retrySince || link.serverBindRetrySince != retrySince)) {
    return grpc::Status::OK;
  }
  if (mode == StartMode::Automatic && (link.serverBindRetrySince || link.serverBindRetryCancelled)) {
    return grpc::Status::OK;
  }
  if (link.state == IEC104Proto::LINK_STATE_RUNNING) {
    if (mode == StartMode::Automatic) {
      LOG_INFO("IEC104 自动启动链路跳过: conn_name={}, 触发来源={}, 原因=链路已在运行", connName, trigger);
    } else {
      LOG_INFO("IEC104 启动连接请求幂等成功: conn_name={}, 原因=链路已在运行", connName);
    }
    return grpc::Status::OK;
  }

  status = checkStartPreconditionsLocked(link);
  if (!status.ok()) {
    link.serverBindRetrySince.reset();
    link.lastError = status.error_message();
    if (mode != StartMode::Manual) {
      LOG_INFO("IEC104 自动启动链路跳过: conn_name={}, 触发来源={}, 点数={}, 原因={}",
               connName, trigger, link.pointTable.Tags().size(), status.error_message());
    }
    return status;
  }
  if (mode == StartMode::Automatic) {
    LOG_INFO("IEC104 自动启动链路: conn_name={}, 触发来源={}, 规则=链路非待删除且至少存在 1 条有效点表记录, 点数={}",
             connName, trigger, link.pointTable.Tags().size());
  }

  // 先摘出上一轮可能残留的订阅线程，真正的停止延后到锁外完成（见上方声明说明）。
  detachDataCenterSubscribeLocked(&link, &staleDataCenterSubscribe);
  detachTimeSyncSubscribeLocked(&link, &staleTimeSyncSubscribe);
  detachCommandSubscribeLocked(&link, &staleCommandSubscribe);

  link.lastReportedByTag.clear();
  // 本次启动后，首条点值重新建立变位基线。
  link.lastReportedSingleByTag.clear();
  link.singleReports = std::make_shared<SinglePointReports>();
  link.connectionState = link.config.role() == IEC104Proto::ROLE_CLIENT
                             ? IEC104Proto::CONNECTION_STATE_CONNECTING
                             : IEC104Proto::CONNECTION_STATE_DISCONNECTED;
  // 替换传输层前先摘除旧传输层回调：此处持锁，旧 transport 析构时若反向回调会重入 mu_ 而死锁。
  // 旧 transport 同时可能仍被待停止的订阅线程以裸指针引用，因此一并摘出、延后到锁外回收。
  // 说明：正常路径下「链路未运行 ⇒ transport 已被 StopLink 摘空」，此处属于兜底处理；
  // 若日后要调整该不变式，必须保持同样的锁外回收方式，否则会重新引入持锁析构/悬垂引用。
  detachTransportCallbacks(link.transport.get());
  if (link.transport) {
    link.modeHistory = link.RetireModeStatus();
  }
  staleTransport = std::move(link.transport);
  link.transport = std::make_unique<TcpLink>(link.config, LinkAlarmTiming{}, link.frameCapture, link.modeHistory);
  link.transport->SetAlarmCallbacks([name = connName](mskdsp::alarm::Kind kind) {
    const auto detail = kind == mskdsp::alarm::Kind::Iec104Interrupted
                            ? "IEC104 链路意外中断后 5 秒内未恢复 STARTDT"
                            : "IEC104 链路启动后 30 秒内未完成首次 STARTDT";
    mskdsp::alarm::Raise(kAlarmModuleName, name, kind, detail);
  }, [name = connName] {
    closeLinkAlarms(name, mskdsp::alarm::EndReason::Recovered);
  });
  configureTransportCallbacksLocked(connName, &link);

  boost::system::error_code bindError;
  status = startTransport_(*link.transport, &bindError, mode == StartMode::Retry);
  if (!status.ok()) {
    link.lastError = status.error_message();
    link.connectionState = IEC104Proto::CONNECTION_STATE_DISCONNECTED;
    if (link.config.role() == IEC104Proto::ROLE_SERVER &&
        bindError == boost::system::errc::make_error_condition(boost::system::errc::address_not_available) &&
        (mode != StartMode::Manual || link.serverBindRetrySince)) {
      if (!link.serverBindRetrySince) {
        link.serverBindRetrySince = std::chrono::steady_clock::now();
        LOG_WARNING("IEC104 监听地址不可用，等待重试: conn_name={}, 本地={}:{}, 触发来源={}",
                    connName, link.config.local().ip(), link.config.local().port(), trigger);
      }
      link.lastError += "，监听地址不可用，正在重试";
    } else {
      link.serverBindRetrySince.reset();
      if (mode != StartMode::Manual) {
        LOG_WARNING("IEC104 自动启动链路失败: conn_name={}, 触发来源={}, 原因={}",
                    connName, trigger, status.error_message());
      }
    }
    // 启动失败的传输层同样移出锁外回收，与上方替换路径保持一致，避免日后 Start 先起线程再失败时持锁析构。
    detachTransportCallbacks(link.transport.get());
    failedTransport = std::move(link.transport);
    return status;
  }

  link.state = IEC104Proto::LINK_STATE_RUNNING;
  link.lastError.clear();
  link.serverBindRetryCancelled = false;
  if (link.serverBindRetrySince) {
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - *link.serverBindRetrySince);
    link.serverBindRetrySince.reset();
    LOG_INFO("IEC104 监听恢复: conn_name={}, 本地={}:{}, 等待毫秒={}",
             connName, link.config.local().ip(), link.config.local().port(), waited.count());
  } else if (mode == StartMode::Automatic) {
    LOG_INFO("IEC104 自动启动链路成功: conn_name={}, 触发来源={}", connName, trigger);
  }
  if (isSlaveStation(link.config)) {
    // 订阅线程始终保持运行；仅对模拟快照中已有的 Tag 屏蔽真实更新。
    startDataCenterSubscribeLocked(connName, &link);
  } else if (isMasterStation(link.config)) {
    startTimeSyncSubscribeLocked(connName, &link);
    startCommandSubscribeLocked(connName, &link);
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::StopLink(const std::string &connName) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::unique_ptr<TcpLink> transport;
  std::shared_ptr<SinglePointReports> reports;
  // 与 StartLink 同理：订阅线程的停止必须在锁外完成；且 transport 必须在订阅线程回收之后再析构
  // （订阅线程以裸指针引用 transport，不能先于它释放）。
  SubscribeShutdown dataCenterSubscribe;
  SubscribeShutdown timeSyncSubscribe;
  SubscribeShutdown commandSubscribe;
  bool pendingDelete = false;
  {
    std::lock_guard lock(mu_);
    const auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    reports = it->second.singleReports;
  }
  {
    // 先等本轮 SOE 写库结束再公开停止状态，避免并发改名后旧名称下又写入事件。
    std::lock_guard reportLock(reports->mutex);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    if (it->second.singleReports != reports) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "停止期间链路已变更，请重试");
    }
    pendingDelete = (it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE);
    if (it->second.CancelServerBindRetry()) {
      LOG_INFO("IEC104 链路停止，取消监听重试: conn_name={}", connName);
    }
    detachDataCenterSubscribeLocked(&it->second, &dataCenterSubscribe);
    detachTimeSyncSubscribeLocked(&it->second, &timeSyncSubscribe);
    detachCommandSubscribeLocked(&it->second, &commandSubscribe);
    it->second.modeHistory = it->second.RetireModeStatus();
    transport = std::move(it->second.transport);
    if (transport) {
      transport->SetAlarmCallbacks({}, {});
    }
    closeLinkAlarms(connName, mskdsp::alarm::EndReason::Stopped);
    it->second.connectionState = IEC104Proto::CONNECTION_STATE_DISCONNECTED;
    it->second.state = pendingDelete ? IEC104Proto::LINK_STATE_PENDING_DELETE : IEC104Proto::LINK_STATE_STOPPED;
  }

  if (transport) {
    transport->Stop();
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::DeleteLink(const std::string &connName) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  status = StopLink(connName);
  if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
    return status;
  }

  grpc::Status dc = dataCenter_.DeleteConnection(connName);
  if (!dc.ok() && dc.error_code() != grpc::StatusCode::NOT_FOUND) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it != linksByName_.end()) {
      it->second.state = IEC104Proto::LINK_STATE_PENDING_DELETE;
      it->second.lastError = dc.error_message();
      auto saveStatus = saveLinksLocked();
      if (!saveStatus.ok()) {
        LOG_ERROR("IEC104 待删除链路配置落盘失败: conn_name={}, 原因={}", connName, saveStatus.error_message());
      }
    }
    return dc;
  }

  // 被删除链路的运行态必须在锁外回收：~LinkRuntime 会 join 订阅线程与传输线程，
  // 而这些线程的回调要反向获取 mu_；此处只把节点摘出，节点句柄在本对象析构时（锁已释放）销毁元素。
  std::unordered_map<std::string, LinkRuntime>::node_type removedLink;
  std::lock_guard<std::mutex> lock(mu_);
  removedLink = linksByName_.extract(connName);
  if (!removedLink.empty() && removedLink.mapped().transport) {
    removedLink.mapped().transport->SetAlarmCallbacks({}, {});
  }
  reservedServerListenByName_.erase(connName);
  status = saveLinksLocked();
  if (!status.ok()) {
    LOG_ERROR("IEC104 删除链路配置落盘失败: conn_name={}, 原因={}", connName, status.error_message());
    return status;
  }
  status = savePointTablesLocked();
  if (!status.ok()) {
    LOG_ERROR("IEC104 删除点表配置落盘失败: conn_name={}, 原因={}", connName, status.error_message());
    return status;
  }
  if (soeStore_) {
    status = soeStore_->DeleteConnection(connName);
    if (!status.ok()) {
      LOG_ERROR("IEC104 删除 SOE 历史失败: conn_name={}, 原因={}", connName, status.error_message());
      return status;
    }
  }
  mskdsp::alarm::DeleteSource(kAlarmModuleName, connName);
  return grpc::Status::OK;
}

grpc::Status LinkManager::UpsertPointTable(const IEC104Proto::UpsertPointTableRequest &request, std::string *savedRevision) {
  auto status = validateConnName(request.conn_name());
  if (!status.ok()) {
    return status;
  }

  std::lock_guard writeLock(pointTableWriteMutex_);
  uint32_t connId = 0;
  IEC104Proto::LinkConfig config;
  PointTable current;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(request.conn_name());
    if (it == linksByName_.end()) {
      return makeNotFound(request.conn_name());
    }
    if (it->second.state == IEC104Proto::LINK_STATE_RUNNING) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新点表前请先停止链路");
    }
    if (it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
    }
    if (request.has_expected_revision() && request.expected_revision() != it->second.pointTableRevision) {
      LOG_WARNING("IEC104 点表版本已变化，拒绝覆盖: conn_name={}", request.conn_name());
      return {grpc::StatusCode::ABORTED, "点表已变化，请重新读取后再保存"};
    }
    connId = it->second.connId;
    config = it->second.config;
    current = it->second.pointTable;
  }

  PointTable next = current;
  status = next.Upsert(request.points(), request.replace());
  if (!status.ok()) {
    return status;
  }

  auto tags = buildDataCenterTags(next, config);
  status = dataCenter_.UpsertConnTags(connId, tags, true);
  if (!status.ok()) {
    return status;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(request.conn_name());
    if (it == linksByName_.end()) {
      return makeNotFound(request.conn_name());
    }
    if (it->second.connId != connId ||
        (request.has_expected_revision() && request.expected_revision() != it->second.pointTableRevision)) {
      return {grpc::StatusCode::ABORTED, "点表更新期间连接或点表已变化，请重新读取"};
    }
    // DataCenter 调用在锁外执行，回到提交点必须再次确认尚未启动链路功能。
    // 否则新点表可能与订阅线程捕获的旧配置同时生效，泄漏旧固定值或真实值。
    if (it->second.state == IEC104Proto::LINK_STATE_RUNNING ||
        it->second.state == IEC104Proto::LINK_STATE_PENDING_DELETE) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表更新期间链路状态发生变化，请停止链路后重试");
    }
    const auto previousRefreshTags = it->second.fixedRefreshTags;
    it->second.fixedRefreshTags.clear();
    for (const auto& tag : next.Tags()) {
      const auto point = next.FindByTag(tag);
      const auto oldByTag = current.FindByTag(tag);
      const auto oldByIoa = point ? current.FindByIoa(point->ioa) : std::nullopt;
      if (point && PointTable::IsSimulationBusinessType(point->businessType) &&
          (point->fixedValueEnabled || (oldByTag && oldByTag->fixedValueEnabled) ||
           (oldByIoa && oldByIoa->fixedValueEnabled) || previousRefreshTags.contains(tag))) {
        it->second.fixedRefreshTags.insert(tag);
      }
    }
    const auto previousTable = it->second.pointTable;
    const auto previousConfigured = it->second.pointTableConfigured;
    it->second.pointTable = std::move(next);
    it->second.pointTableConfigured = true;
    status = savePointTablesLocked();
    if (!status.ok()) {
      // 落盘失败不能让新固定值只在内存中生效，避免上位机显示保存失败但重启前行为已改变。
      it->second.pointTable = previousTable;
      it->second.pointTableConfigured = previousConfigured;
      it->second.fixedRefreshTags = previousRefreshTags;
      LOG_ERROR("IEC104 点表配置落盘失败: conn_name={}, 原因={}", request.conn_name(), status.error_message());
      return status;
    }
    it->second.pointTableRevision = mskdsp::display::NewTableRevision();
    if (savedRevision) *savedRevision = it->second.pointTableRevision;
    it->second.lastReportedByTag.clear();
    it->second.lastReportedSingleByTag.clear();
    it->second.simulationValues.clear();
    it->second.simulationPeriodic.Disable();
  }
  LOG_INFO("IEC104 点表配置更新成功，当前不会自动启动链路连接功能，等待显式调用 StartLink: conn_name={}", request.conn_name());
  return grpc::Status::OK;
}

grpc::Status LinkManager::GetPointTable(const std::string &connName, IEC104Proto::PointTable *out,
                                       const IEC104Proto::PointPageQuery *page) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  if (page) {
    out->Clear();
    out->set_conn_name(connName);
    out->mutable_page()->set_revision(it->second.pointTableRevision);
    return it->second.pointTable.ReadPage(*page, out);
  }
  it->second.pointTable.ToProto(connName, out);
  mskdsp::display::SetTableCounts(out->mutable_page(), out->points_size(), 0, it->second.pointTableRevision);
  return grpc::Status::OK;
}

grpc::Status LinkManager::QuerySoe(const IEC104Proto::QuerySoeRequest &request,
                                   IEC104Proto::QuerySoeResponse *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  const auto validation = validateConnName(request.conn_name());
  if (!validation.ok()) {
    return validation;
  }

  SoeQueryOptions options;
  if (request.has_start_ts_ms()) {
    options.startTsMs = request.start_ts_ms();
  }
  if (request.has_end_ts_ms()) {
    options.endTsMs = request.end_ts_ms();
  }
  if (request.has_ioa()) {
    options.ioa = request.ioa();
  }
  switch (request.acknowledged_filter()) {
    case IEC104Proto::SOE_ACKNOWLEDGED_FILTER_ALL:
      options.acknowledgedFilter = SoeAcknowledgedFilter::kAll;
      break;
    case IEC104Proto::SOE_ACKNOWLEDGED_FILTER_ACKNOWLEDGED:
      options.acknowledgedFilter = SoeAcknowledgedFilter::kAcknowledged;
      break;
    case IEC104Proto::SOE_ACKNOWLEDGED_FILTER_UNACKNOWLEDGED:
      options.acknowledgedFilter = SoeAcknowledgedFilter::kUnacknowledged;
      break;
    default:
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "SOE 确认状态筛选值非法");
  }
  options.pageSize = request.page_size();
  if (request.has_before_event_sequence()) {
    options.beforeEventSequence = request.before_event_sequence();
  }

  uint32_t connId = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto link = linksByName_.find(request.conn_name());
    if (link == linksByName_.end()) {
      return makeNotFound(request.conn_name());
    }
    connId = link->second.connId;
  }
  if (!soeStore_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "SOE 存储未启用");
  }

  SoeQueryResult queryResult;
  auto status = soeStore_->Query(request.conn_name(), options, &queryResult);
  if (!status.ok()) {
    LOG_ERROR("IEC104 查询 SOE 历史失败: conn_name={}, 原因={}", request.conn_name(), status.error_message());
    return status;
  }

  out->Clear();
  for (const auto &record : queryResult.records) {
    auto *event = out->add_events();
    event->set_event_sequence(record.eventSequence);
    event->set_conn_name(record.connName);
    event->set_ioa(record.ioa);
    event->set_state(record.state);
    event->set_ts_ms(record.tsMs);
    event->set_quality(record.quality);
    event->set_acknowledged(record.acknowledged);
  }
  // 历史读取在锁外完成，仅对返回页查当前 IOA 索引，避免上位机另取整张点表。
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto link = linksByName_.find(request.conn_name());
    if (link == linksByName_.end() || link->second.connId != connId) {
      return {grpc::StatusCode::ABORTED, "SOE 查询期间连接已变化，请刷新后重试"};
    }
    for (auto &event : *out->mutable_events()) {
      event.set_point_tag(link->second.pointTable.TagByIoa(event.ioa()));
    }
  }
  out->set_has_more(queryResult.hasMore);
  if (queryResult.nextEventSequence.has_value()) {
    out->set_next_event_sequence(queryResult.nextEventSequence.value());
  }
  out->set_total_count(static_cast<uint32_t>(queryResult.totalCount));
  out->set_unacknowledged_count(static_cast<uint32_t>(queryResult.unacknowledgedCount));
  LOG_DEBUG("IEC104 SOE 历史已关联当前点表标签: conn_name={}, 返回条数={}, 总条数={}, 未确认条数={}",
            request.conn_name(),
            out->events_size(),
            out->total_count(),
            out->unacknowledged_count());
  return grpc::Status::OK;
}

grpc::Status LinkManager::SendTimeSync(const std::string &connName, int64_t tsMs) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  if (it->second.state != IEC104Proto::LINK_STATE_RUNNING || !it->second.transport) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路未运行");
  }
  if (!isMasterStation(it->second.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "仅主站允许主动对时");
  }

  LOG_INFO("IEC104 触发主动对时: conn_name={}, ts_ms={}", connName, tsMs);
  it->second.transport->SendTimeSync(tsMs);
  return grpc::Status::OK;
}

std::string LinkManager::normalizeTimeSyncTag(const IEC104Proto::LinkConfig &config) {
  if (!config.time_sync_tag().empty()) {
    return config.time_sync_tag();
  }
  return kDefaultTimeSyncTag;
}

}  // namespace IEC104
