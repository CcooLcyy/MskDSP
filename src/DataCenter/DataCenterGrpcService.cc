#include "DataCenterGrpcService.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <openssl/sha.h>

#include "DataCenterCore.h"
#include "DataCenterQuality.hpp"
#include "DataCenterStateStore.h"
#include "DataCenterVisiblePoints.hpp"
#include "DisplayTransport.hpp"
#include "Logger.h"

namespace DataCenter {
namespace {
constexpr size_t kRouteSampleLimit = 3;
constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

// 仅比较本次查询快照，避免在总线锁内序列化和计算摘要。比对失败时保留原响应。
void checkKnownRoutes(std::string_view known, DataCenterProto::ListRoutesResponse& response) {
  if (known.size() != SHA256_DIGEST_LENGTH) return;
  std::string wire;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  if (!response.SerializeToString(&wire) || SHA256(reinterpret_cast<const unsigned char*>(wire.data()), wire.size(), digest) == nullptr) {
    LOG_WARNING("DataCenter 路由摘要计算失败，返回完整查询结果，路由数={}", response.routes_size());
    return;
  }
  const bool matched = known == std::string_view(reinterpret_cast<const char*>(digest), sizeof(digest));
  LOG_DEBUG("DataCenter 路由回读校验完成，路由数={}，摘要一致={}", response.routes_size(), matched);
  if (matched) {
    response.clear_routes();
    response.set_not_modified(true);
  }
}

std::string formatBytesHexPreview(const std::string& bytes, size_t maxLen = 32) {
  std::ostringstream oss;
  oss << std::uppercase << std::hex << std::setfill('0');
  const auto total = bytes.size();
  const auto count = std::min(total, maxLen);
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) {
      oss << ' ';
    }
    const auto byte = static_cast<unsigned char>(bytes[i]);
    oss << std::setw(2) << static_cast<unsigned>(byte);
  }
  if (total > maxLen) {
    oss << " ...";
  }
  return oss.str();
}

const char* qualityToString(DataCenterProto::Quality quality) {
  switch (quality) {
    case DataCenterProto::QUALITY_GOOD:
      return "良好";
    case DataCenterProto::QUALITY_BAD:
      return "异常";
    case DataCenterProto::QUALITY_UNCERTAIN:
      return "不确定";
    case DataCenterProto::QUALITY_UNSPECIFIED:
    default:
      return "未指定";
  }
}

// 将明细位是否提供及完整数值附加到既有品质日志，便于追踪兼容摘要。
template <typename Message>
std::string formatQualityWithFlags(const Message& message) {
  return std::string(qualityToString(message.quality())) +
         ", 品质位=" + detail::FormatQualityFlags(message);
}

std::string formatPointValue(const DataCenterProto::PointValue& value) {
  switch (value.kind_case()) {
    case DataCenterProto::PointValue::kBoolValue:
      return std::string("类型=布尔, 值=") + (value.bool_value() ? "真" : "假");
    case DataCenterProto::PointValue::kIntValue:
      return "类型=整数, 值=" + std::to_string(value.int_value());
    case DataCenterProto::PointValue::kDoubleValue:
      return "类型=双精度, 值=" + std::to_string(value.double_value());
    case DataCenterProto::PointValue::kDecimalValue:
      return "类型=精确十进制, 值=" + value.decimal_value();
    case DataCenterProto::PointValue::kStringValue:
      return "类型=字符串, 长度=" +
             std::to_string(value.string_value().size()) +
             ", 十六进制=" + formatBytesHexPreview(value.string_value());
    case DataCenterProto::PointValue::kBytesValue: {
      const auto& bytes = value.bytes_value();
      return "类型=字节串, 长度=" + std::to_string(bytes.size()) +
             ", 十六进制=" + formatBytesHexPreview(bytes);
    }
    case DataCenterProto::PointValue::KIND_NOT_SET:
    default:
      return "类型=未设置";
  }
}

std::string contextPeer(grpc::ServerContext* context) {
  if (context == nullptr) {
    return "未知调用方";
  }
  auto peer = context->peer();
  if (peer.empty()) {
    return "未知调用方";
  }
  return peer;
}

std::string buildModuleUnixSocketAddress(const std::string& moduleName) {
  auto dir = std::filesystem::path("./socket");
  std::error_code ec;
  auto absDir = std::filesystem::absolute(dir, ec);
  if (ec) {
    absDir = dir;
  }
  auto sockPath = absDir / (moduleName + ".sock");
  return "unix:" + sockPath.string();
}

void appendHash(uint64_t* hash, const std::string& value) {
  if (hash == nullptr) {
    return;
  }
  for (const auto ch : value) {
    *hash ^= static_cast<unsigned char>(ch);
    *hash *= kFnvPrime;
  }
  *hash ^= 0xff;
  *hash *= kFnvPrime;
}

void appendHash(uint64_t* hash, uint32_t value) {
  appendHash(hash, std::to_string(value));
}

std::string formatHash(uint64_t hash) {
  std::ostringstream oss;
  oss << std::uppercase << std::hex << std::setfill('0') << std::setw(16) << hash;
  return oss.str();
}

std::string formatEndpointForLog(const DataCenterProto::Endpoint& endpoint) {
  std::ostringstream oss;
  oss << "{module_name=" << endpoint.module_name()
      << ", conn_name=" << endpoint.conn_name()
      << ", conn_id=" << endpoint.conn_id()
      << ", tag=" << endpoint.tag() << "}";
  return oss.str();
}

std::string formatRouteForLog(const DataCenterProto::Route& route) {
  return "src=" + formatEndpointForLog(route.src()) + " -> dst=" + formatEndpointForLog(route.dst());
}

void appendRouteHash(uint64_t* hash, const DataCenterProto::Route& route) {
  appendHash(hash, route.src().module_name());
  appendHash(hash, route.src().conn_name());
  appendHash(hash, route.src().conn_id());
  appendHash(hash, route.src().tag());
  appendHash(hash, route.dst().module_name());
  appendHash(hash, route.dst().conn_name());
  appendHash(hash, route.dst().conn_id());
  appendHash(hash, route.dst().tag());
}

struct RouteSummary {
  int total{0};
  int business{0};
  std::string hash;
  std::string sample;
};

template <typename Routes>
RouteSummary summarizeRoutes(const Routes& routes) {
  RouteSummary summary;
  summary.total = static_cast<int>(routes.size());
  uint64_t hash = kFnvOffset;
  std::ostringstream sample;
  int index = 0;
  for (const auto& route : routes) {
    appendRouteHash(&hash, route);
    if (index < static_cast<int>(kRouteSampleLimit)) {
      if (index > 0) {
        sample << " | ";
      }
      sample << formatRouteForLog(route);
    }
    ++index;
  }
  summary.business = summary.total;
  summary.hash = formatHash(hash);
  if (summary.total == 0) {
    summary.sample = "空";
  } else {
    if (summary.total > static_cast<int>(kRouteSampleLimit)) {
      sample << " | ... 共" << summary.total << "条";
    }
    summary.sample = sample.str();
  }
  return summary;
}

struct RouteFileState {
  std::string path;
  std::string exists{"未知"};
  std::string size{"未知"};
  std::string writeTimeTicks{"未知"};
  std::string error;
  bool existsValue{false};
  bool sizeKnown{false};
  std::uintmax_t sizeValue{0};
};

void appendFileStateError(RouteFileState* state, const char* action, const std::error_code& ec) {
  if (!state->error.empty()) {
    state->error += "; ";
  }
  state->error += action;
  state->error += "失败: ";
  state->error += ec.message();
}

// 配置库由各模块共享，诊断只取元数据，避免在全局锁内扫描整份文件。
RouteFileState inspectRouteFileState(const std::filesystem::path& path) {
  RouteFileState state;
  state.path = path.string();
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    appendFileStateError(&state, "检查存在性", ec);
    return state;
  }
  state.exists = exists ? "true" : "false";
  state.existsValue = exists;
  if (!exists) {
    return state;
  }

  ec.clear();
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) {
    appendFileStateError(&state, "获取大小", ec);
  } else {
    state.size = std::to_string(size);
    state.sizeKnown = true;
    state.sizeValue = size;
  }

  ec.clear();
  const auto mtime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    appendFileStateError(&state, "获取修改时间", ec);
  } else {
    state.writeTimeTicks = std::to_string(mtime.time_since_epoch().count());
  }

  return state;
}

bool isExistingFileWithSize(const RouteFileState& state, std::uintmax_t size) {
  return state.existsValue && state.sizeKnown && state.sizeValue == size;
}

bool containsTraceWarning(const std::string& message) {
  return message.rfind("告警:", 0) == 0;
}

void logStateStoreTrace(const std::string& source, const RouteSummary& summary, const std::string& message) {
  if (containsTraceWarning(message)) {
    LOG_WARNING("DataCenter 状态持久化详细流程: 来源={}, routes_size={}, 业务路由数={}, 路由hash={}, {}",
                source, summary.total, summary.business, summary.hash, message);
    return;
  }
  LOG_INFO("DataCenter 状态持久化详细流程: 来源={}, routes_size={}, 业务路由数={}, 路由hash={}, {}",
           source, summary.total, summary.business, summary.hash, message);
}

RouteFileState logStateStoreFiles(const char* phase, const DataCenterStateStore& stateStore, const RouteSummary& summary, const std::string& source = {}) {
  auto databaseFile = inspectRouteFileState(stateStore.databasePath());
  LOG_INFO("DataCenter 状态持久化数据库状态: 阶段={}, 来源={}, routes_size={}, 业务路由数={}, 路由hash={}, 数据库路径={}, 数据库存在={}, 数据库大小={}, 数据库修改时间ticks={}, 数据库状态错误={}",
           phase, source, summary.total, summary.business, summary.hash,
           databaseFile.path, databaseFile.exists, databaseFile.size, databaseFile.writeTimeTicks, databaseFile.error);
  return databaseFile;
}

RouteSummary unknownRouteSummary() {
  RouteSummary summary;
  summary.total = -1;
  summary.business = -1;
  summary.hash = "未知";
  summary.sample = "未知";
  return summary;
}
}  // namespace

struct DataCenterGrpcServiceImpl::Impl {
  struct Subscriber {
    uint64_t id{};
    uint32_t connId{};
    std::unordered_set<std::string> tagsFilter;
    uint64_t dropped{0};
    std::chrono::steady_clock::time_point lastDropLog{};

    std::mutex mu;
    std::condition_variable cv;
    std::deque<DataCenterProto::PointUpdate> queue;
    bool closed{false};
  };

  struct Delivery {
    const DataCenterProto::PointUpdate* update{nullptr};
    std::vector<std::shared_ptr<Subscriber>> subscribers;
  };

  // 同一目标连接上的同步命令需要按 DataCenter 受理顺序串行调用目标模块。
  // 不同目标连接使用不同的 lane，避免无关连接相互阻塞。
  struct CommandLane {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t nextTicket{0};
    uint64_t servingTicket{0};
    std::unordered_set<uint64_t> cancelledTickets;
  };

  struct CommandLease {
    std::shared_ptr<CommandLane> lane;
    uint64_t ticket{0};
    bool active{false};

    ~CommandLease() { release(); }

    void release() {
      if (!active || !lane) {
        return;
      }
      {
        std::lock_guard<std::mutex> lock(lane->mu);
        if (lane->servingTicket == ticket) {
          ++lane->servingTicket;
          while (lane->cancelledTickets.erase(lane->servingTicket) > 0) {
            ++lane->servingTicket;
          }
        } else {
          // 仅用于防御性处理；正常路径中持有 lease 的 ticket 必为当前服务号。
          lane->cancelledTickets.erase(ticket);
        }
      }
      active = false;
      lane->cv.notify_all();
    }
  };

  static constexpr size_t kMaxQueueSize = 10000;
  static constexpr auto kSubscriberWaitTimeout = std::chrono::milliseconds(200);
  static constexpr auto kDropLogInterval = std::chrono::seconds(5);

  std::mutex mu;
  DataCenterCore core;
  VisiblePointViews visibleViews;
  DataCenterStateStore stateStore;
  // 完整状态保存失败后保留标记，避免将仅存在于内存的变更当作已持久化。
  bool stateNeedsPersistence{false};

  std::mutex commandLanesMu;
  std::unordered_map<std::string, std::shared_ptr<CommandLane>> commandLanes;

  uint64_t nextSubscriberId{0};
  std::unordered_map<uint32_t, std::unordered_map<uint64_t, std::shared_ptr<Subscriber>>> subscribersByConn;

  static std::string commandLaneKey(const DataCenterProto::Endpoint& endpoint) {
    std::string key;
    key.reserve(endpoint.module_name().size() + endpoint.conn_name().size() + 1);
    key.append(endpoint.module_name());
    key.push_back('\0');
    key.append(endpoint.conn_name());
    return key;
  }

  std::shared_ptr<CommandLane> getCommandLane(const DataCenterProto::Endpoint& endpoint) {
    const auto key = commandLaneKey(endpoint);
    std::lock_guard<std::mutex> lock(commandLanesMu);
    auto& lane = commandLanes[key];
    if (!lane) {
      lane = std::make_shared<CommandLane>();
    }
    return lane;
  }

  static uint64_t reserveCommandTicket(const std::shared_ptr<CommandLane>& lane) {
    std::lock_guard<std::mutex> lock(lane->mu);
    return lane->nextTicket++;
  }

  static grpc::Status waitCommandTicket(const std::shared_ptr<CommandLane>& lane,
                                         uint64_t ticket,
                                         grpc::ServerContext* context,
                                         std::chrono::system_clock::time_point deadline,
                                         CommandLease* lease) {
    if (lease == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "命令 lease 为空");
    }
    std::unique_lock<std::mutex> lock(lane->mu);
    while (lane->servingTicket != ticket) {
      if (context != nullptr && context->IsCancelled()) {
        lane->cancelledTickets.emplace(ticket);
        while (lane->cancelledTickets.erase(lane->servingTicket) > 0) {
          ++lane->servingTicket;
        }
        lock.unlock();
        lane->cv.notify_all();
        return grpc::Status(grpc::StatusCode::CANCELLED, "DataCenter 同步命令排队期间已取消");
      }
      if (deadline <= std::chrono::system_clock::now()) {
        lane->cancelledTickets.emplace(ticket);
        while (lane->cancelledTickets.erase(lane->servingTicket) > 0) {
          ++lane->servingTicket;
        }
        lock.unlock();
        lane->cv.notify_all();
        return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "DataCenter 同步命令排队超时");
      }
      const auto wakeAt = std::min(deadline,
                                   std::chrono::system_clock::now() + std::chrono::milliseconds(5));
      lane->cv.wait_until(lock, wakeAt);
    }
    lease->lane = lane;
    lease->ticket = ticket;
    lease->active = true;
    return grpc::Status::OK;
  }

  std::vector<std::shared_ptr<Subscriber>> matchSubscribersLocked(uint32_t dstConnId, const std::string& dstTag) {
    std::vector<std::shared_ptr<Subscriber>> result;
    auto it = subscribersByConn.find(dstConnId);
    if (it == subscribersByConn.end()) {
      return result;
    }

    result.reserve(it->second.size());
    for (const auto& [_, sub] : it->second) {
      if (!sub) {
        continue;
      }
      if (!sub->tagsFilter.empty() && !sub->tagsFilter.contains(dstTag)) {
        continue;
      }
      result.emplace_back(sub);
    }
    return result;
  }

  static void enqueue(const std::shared_ptr<Subscriber>& sub, const DataCenterProto::PointUpdate& update) {
    bool shouldLogDrop = false;
    uint64_t droppedTotal = 0;
    uint32_t connId = 0;
    size_t queueSize = 0;
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(sub->mu);
      if (sub->closed) {
        return;
      }
      size_t droppedNow = 0;
      while (sub->queue.size() >= kMaxQueueSize) {
        sub->queue.pop_front();
        ++droppedNow;
      }
      if (droppedNow > 0) {
        sub->dropped += droppedNow;
        if (now - sub->lastDropLog >= kDropLogInterval) {
          sub->lastDropLog = now;
          shouldLogDrop = true;
          droppedTotal = sub->dropped;
          connId = sub->connId;
        }
      }
      sub->queue.emplace_back(update);
      if (shouldLogDrop) {
        queueSize = sub->queue.size();
      }
    }
    if (shouldLogDrop) {
      LOG_WARNING("DataCenter 订阅队列丢弃消息: conn_id={}, 已丢弃总数={}, 队列长度={}",
                  connId, droppedTotal, queueSize);
    }
    sub->cv.notify_one();
  }

  void removeSubscriber(uint32_t connId, uint64_t id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = subscribersByConn.find(connId);
    if (it == subscribersByConn.end()) {
      return;
    }
    it->second.erase(id);
    if (it->second.empty()) {
      subscribersByConn.erase(it);
    }
  }

  void closeSubscribersLocked(uint32_t connId) {
    auto it = subscribersByConn.find(connId);
    if (it == subscribersByConn.end()) {
      return;
    }

    for (const auto &[_, sub] : it->second) {
      if (!sub) {
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(sub->mu);
        sub->closed = true;
      }
      sub->cv.notify_all();
    }
    subscribersByConn.erase(it);
  }

  DataCenterProto::DataCenterState dumpStateLocked() const {
    DataCenterProto::DataCenterState state;
    *state.mutable_connections() = core.DumpConnectionsConfig();
    *state.mutable_conn_tags() = core.DumpConnTagsConfig();
    *state.mutable_routes() = core.DumpRoutesConfig();
    return state;
  }

  grpc::Status saveStateLocked(const std::string& source) {
    stateNeedsPersistence = true;
    auto state = dumpStateLocked();
    const auto summary = summarizeRoutes(state.routes().routes());
    LOG_INFO("DataCenter 准备保存完整状态: 来源={}, connections={}, conn_tags={}, routes_size={}, 业务路由数={}, 路由hash={}, 路由样本={}",
             source, state.connections().conns_size(), state.conn_tags().conn_tags_size(),
             summary.total, summary.business, summary.hash, summary.sample);
    if (summary.total == 0) {
      LOG_WARNING("DataCenter 准备保存完整状态且路由为空: 来源={}, connections={}, conn_tags={}, routes_size=0, 业务路由数=0, 路由hash={}",
                  source, state.connections().conns_size(), state.conn_tags().conn_tags_size(), summary.hash);
    }
    logStateStoreFiles("状态落盘前", stateStore, summary, source);
    auto status = stateStore.Save(state, [source, summary](const std::string& message) {
      logStateStoreTrace(source, summary, message);
    });
    if (!status.ok()) {
      LOG_ERROR("DataCenter 完整状态落盘失败: 来源={}, connections={}, conn_tags={}, routes_size={}, 业务路由数={}, 路由hash={}, 原因={}",
                source, state.connections().conns_size(), state.conn_tags().conn_tags_size(),
                summary.total, summary.business, summary.hash, status.error_message());
      logStateStoreFiles("状态落盘失败后", stateStore, summary, source);
    } else {
      stateNeedsPersistence = false;
      const auto databaseFile = logStateStoreFiles("状态落盘后", stateStore, summary, source);
      if (isExistingFileWithSize(databaseFile, 0)) {
        LOG_WARNING("DataCenter 完整状态落盘后数据库文件大小为0: 来源={}, connections={}, conn_tags={}, routes_size={}, 业务路由数={}, 路由hash={}, 数据库路径={}",
                    source, state.connections().conns_size(), state.conn_tags().conn_tags_size(),
                    summary.total, summary.business, summary.hash, databaseFile.path);
      }
    }
    return status;
  }
};

DataCenterGrpcServiceImpl::DataCenterGrpcServiceImpl() :
  impl_(std::make_unique<DataCenterGrpcServiceImpl::Impl>()) {
  DataCenterProto::DataCenterState state;
  auto loadSummary = unknownRouteSummary();
  logStateStoreFiles("启动模块 DataCenter 加载完整状态前", impl_->stateStore, loadSummary, "启动模块 DataCenter 加载完整状态");
  auto status = impl_->stateStore.Load(&state, [loadSummary](const std::string& message) {
    logStateStoreTrace("启动模块 DataCenter 加载完整状态", loadSummary, message);
  });
  if (!status.ok()) {
    LOG_ERROR("DataCenter 完整状态加载失败: {}", status.error_message());
    return;
  }

  const auto summary = summarizeRoutes(state.routes().routes());
  logStateStoreFiles("启动模块 DataCenter 加载完整状态后", impl_->stateStore, summary, "启动模块 DataCenter 加载完整状态");
  if (state.connections().conns_size() == 0 && state.connections().next_conn_id() == 0 &&
      state.conn_tags().conn_tags_size() == 0 && summary.total == 0) {
    LOG_INFO("DataCenter 完整状态为空，启动模块 DataCenter 将以空状态运行");
    return;
  }

  status = impl_->core.ReplaceConnectionsConfig(state.connections());
  if (!status.ok()) {
    LOG_ERROR("DataCenter 完整状态中的连接注册表应用失败: {}", status.error_message());
    return;
  }
  status = impl_->core.ReplaceConnTagsConfig(state.conn_tags());
  if (!status.ok()) {
    LOG_ERROR("DataCenter 完整状态中的连接标签注册表应用失败: {}", status.error_message());
    return;
  }
  status = impl_->core.ReplaceRoutesConfig(state.routes());
  if (!status.ok()) {
    LOG_ERROR("DataCenter 完整状态中的路由应用失败: {}", status.error_message());
    return;
  }

  if (summary.total == 0) {
    LOG_WARNING("DataCenter 完整状态中的路由为空: connections={}, conn_tags={}, routes_size=0, 路由hash={}",
                state.connections().conns_size(), state.conn_tags().conn_tags_size(), summary.hash);
  }
  LOG_INFO("DataCenter 已加载完整状态: connections={}, conn_tags={}, routes_size={}, 业务路由数={}, 路由hash={}, 路由样本={}",
           state.connections().conns_size(), state.conn_tags().conn_tags_size(),
           summary.total, summary.business, summary.hash, summary.sample);
}
DataCenterGrpcServiceImpl::~DataCenterGrpcServiceImpl() = default;

grpc::Status DataCenterGrpcServiceImpl::UpsertConnection(grpc::ServerContext* context, const DataCenterProto::UpsertConnectionRequest* request, DataCenterProto::Empty*) {
  if (request == nullptr) {
    LOG_ERROR("DataCenter UpsertConnection 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  const auto& conn = request->conn();
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto status = impl_->core.UpsertConnection(*request);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 更新连接失败: module_name={}, conn_name={}, conn_id={}, 原因={}",
              conn.module_name(), conn.conn_name(), conn.conn_id(), status.error_message());
    return status;
  }
  status = impl_->saveStateLocked("更新连接接口 调用方=" + contextPeer(context) + ", module_name=" + conn.module_name() +
                                  ", conn_name=" + conn.conn_name() + ", conn_id=" + std::to_string(conn.conn_id()));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 更新连接落盘失败: module_name={}, conn_name={}, conn_id={}, 原因={}",
              conn.module_name(), conn.conn_name(), conn.conn_id(), status.error_message());
    return status;
  }
  LOG_INFO("DataCenter 已更新连接: module_name={}, conn_name={}, conn_id={}",
           conn.module_name(), conn.conn_name(), conn.conn_id());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::ListConnections(grpc::ServerContext* context, const DataCenterProto::Empty*, DataCenterProto::ListConnectionsResponse* response) {
  if (response == nullptr) {
    LOG_ERROR("DataCenter ListConnections 响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    *response = impl_->core.ListConnections();
  }
  LOG_DEBUG("DataCenter 已返回连接目录和标签数，连接数={}", response->conns_size());
  mskdsp::display::PrepareResponse(context, *response, "DataCenter.ListConnections");
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::GetOrCreateConnection(grpc::ServerContext* context, const DataCenterProto::GetOrCreateConnectionRequest* request, DataCenterProto::ConnectionInfo* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter GetOrCreateConnection 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  const auto& key = request->key();

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto status = impl_->core.GetConnectionByKey(key, response);
  if (status.ok() && !impl_->stateNeedsPersistence) {
    LOG_DEBUG("DataCenter 已有连接状态无变化，跳过重复落盘: module_name={}, conn_name={}, conn_id={}", key.module_name(), key.conn_name(), response->conn_id());
    return grpc::Status::OK;
  }
  if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
    LOG_ERROR("DataCenter 查询连接失败: module_name={}, conn_name={}, 原因={}", key.module_name(), key.conn_name(), status.error_message());
    return status;
  }
  if (impl_->stateNeedsPersistence) {
    LOG_INFO("DataCenter 存在未落盘状态，获取连接时重试保存: module_name={}, conn_name={}", key.module_name(), key.conn_name());
  }
  status = impl_->core.GetOrCreateConnection(*request, response);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 获取/创建连接失败: module_name={}, conn_name={}, 原因={}",
              key.module_name(), key.conn_name(), status.error_message());
    return status;
  }
  status = impl_->saveStateLocked("获取/创建连接接口 调用方=" + contextPeer(context) + ", module_name=" + key.module_name() +
                                  ", conn_name=" + key.conn_name() + ", conn_id=" + std::to_string(response->conn_id()));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 获取/创建连接落盘失败: module_name={}, conn_name={}, 原因={}",
              key.module_name(), key.conn_name(), status.error_message());
    return status;
  }
  LOG_INFO("DataCenter 已获取/创建连接: module_name={}, conn_name={}, conn_id={}",
           response->module_name(), response->conn_name(), response->conn_id());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::RenameConnection(grpc::ServerContext* context, const DataCenterProto::RenameConnectionRequest* request, DataCenterProto::ConnectionInfo* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter RenameConnection 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  const auto& oldKey = request->old_key();
  const auto& newKey = request->new_key();

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto status = impl_->core.RenameConnection(*request, response);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 重命名连接失败: old=({}, {}), new=({}, {}), 原因={}",
              oldKey.module_name(), oldKey.conn_name(), newKey.module_name(), newKey.conn_name(), status.error_message());
    return status;
  }
  status = impl_->saveStateLocked("重命名连接接口 调用方=" + contextPeer(context) + ", old=(" + oldKey.module_name() + ", " + oldKey.conn_name() +
                                  "), new=(" + newKey.module_name() + ", " + newKey.conn_name() + "), conn_id=" +
                                  std::to_string(response->conn_id()));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 重命名连接落盘失败: old=({}, {}), new=({}, {}), 原因={}",
              oldKey.module_name(), oldKey.conn_name(), newKey.module_name(), newKey.conn_name(), status.error_message());
    return status;
  }
  LOG_INFO("DataCenter 已重命名连接: old=({}, {}), new=({}, {}), conn_id={}",
           oldKey.module_name(), oldKey.conn_name(), newKey.module_name(), newKey.conn_name(), response->conn_id());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::DeleteConnection(grpc::ServerContext* context, const DataCenterProto::DeleteConnectionRequest* request, DataCenterProto::Empty*) {
  const auto peer = contextPeer(context);
  if (request == nullptr) {
    LOG_ERROR("DataCenter DeleteConnection 请求为空: 调用方={}", peer);
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  const auto beforeSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  LOG_INFO("DataCenter 收到删除连接请求: 调用方={}, module_name={}, conn_name={}, 写入前总路由数={}, 写入前业务路由数={}, 写入前路由hash={}",
           peer, request->key().module_name(), request->key().conn_name(),
           beforeSummary.total, beforeSummary.business, beforeSummary.hash);

  DataCenterProto::ConnectionInfo conn;
  auto status = impl_->core.GetConnectionByKey(request->key(), &conn);
  if (!status.ok()) {
    const auto& key = request->key();
    LOG_ERROR("DataCenter 删除连接失败: 调用方={}, module_name={}, conn_name={}, 原因={}",
              peer, key.module_name(), key.conn_name(), status.error_message());
    return status;
  }

  status = impl_->core.DeleteConnection(*request);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 删除连接失败: 调用方={}, module_name={}, conn_name={}, conn_id={}, 原因={}",
              peer, conn.module_name(), conn.conn_name(), conn.conn_id(), status.error_message());
    return status;
  }

  impl_->closeSubscribersLocked(conn.conn_id());

  status = impl_->saveStateLocked("删除连接接口 调用方=" + peer + ", module_name=" + conn.module_name() +
                                  ", conn_name=" + conn.conn_name() + ", conn_id=" + std::to_string(conn.conn_id()));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 删除连接落盘失败: 调用方={}, module_name={}, conn_name={}, conn_id={}, 原因={}",
              peer, conn.module_name(), conn.conn_name(), conn.conn_id(), status.error_message());
    return status;
  }

  const auto afterSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  if (beforeSummary.total > 0 && afterSummary.total == 0) {
    LOG_WARNING("DataCenter 删除连接后路由被清空: 调用方={}, module_name={}, conn_name={}, conn_id={}, 写入前总路由数={}, 写入后总路由数={}, 写入前业务路由数={}, 写入后业务路由数={}, 写入前路由hash={}, 写入后路由hash={}",
                peer, conn.module_name(), conn.conn_name(), conn.conn_id(),
                beforeSummary.total, afterSummary.total,
                beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  }
  LOG_INFO("DataCenter 已删除连接: 调用方={}, module_name={}, conn_name={}, conn_id={}, 写入前总路由数={}, 删除后总路由数={}, 写入前业务路由数={}, 删除后业务路由数={}, 写入前路由hash={}, 删除后路由hash={}",
           peer, conn.module_name(), conn.conn_name(), conn.conn_id(),
           beforeSummary.total, afterSummary.total,
           beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::UpsertConnTags(grpc::ServerContext* context, const DataCenterProto::UpsertConnTagsRequest* request, DataCenterProto::Empty*) {
  if (request == nullptr) {
    LOG_ERROR("DataCenter UpsertConnTags 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  bool changed = false;
  auto status = impl_->core.UpsertConnTags(*request, &changed);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 更新连接标签注册表失败: conn_id={}, 标签数={}, replace={}, 原因={}",
              request->conn_id(), request->tags_size(), request->replace(), status.error_message());
    return status;
  }
  if (!changed && !impl_->stateNeedsPersistence) {
    LOG_DEBUG("DataCenter 连接标签和路由无变化，跳过重复落盘: conn_id={}, 标签数={}, replace={}",
              request->conn_id(), request->tags_size(), request->replace());
    return grpc::Status::OK;
  }
  if (impl_->stateNeedsPersistence) {
    LOG_INFO("DataCenter 存在未落盘状态，注册连接标签时重试保存: conn_id={}", request->conn_id());
  }
  status = impl_->saveStateLocked("更新连接标签注册表接口 调用方=" + contextPeer(context) +
                                  ", conn_id=" + std::to_string(request->conn_id()) +
                                  ", replace=" + (request->replace() ? std::string("true") : std::string("false")));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 连接标签注册表落盘失败: conn_id={}, 标签数={}, replace={}, 原因={}",
              request->conn_id(), request->tags_size(), request->replace(), status.error_message());
    return status;
  }
  LOG_INFO("DataCenter 已更新连接标签注册表: conn_id={}, 标签数={}, replace={}",
           request->conn_id(), request->tags_size(), request->replace());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::GetConnTags(grpc::ServerContext* context, const DataCenterProto::GetConnTagsRequest* request, DataCenterProto::ConnTags* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter GetConnTags 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  grpc::Status status;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    status = impl_->core.GetConnTags(request->conn_id(), response);
  }
  if (status.ok()) mskdsp::display::PrepareResponse(context, *response, "DataCenter.GetConnTags");
  return status;
}

grpc::Status DataCenterGrpcServiceImpl::UpsertRoutes(grpc::ServerContext* context, const DataCenterProto::UpsertRoutesRequest* request, DataCenterProto::Empty*) {
  const auto peer = contextPeer(context);
  if (request == nullptr) {
    LOG_ERROR("DataCenter UpsertRoutes 请求为空: 调用方={}", peer);
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  const auto requestSummary = summarizeRoutes(request->routes());
  const auto beforeSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  LOG_INFO("DataCenter 收到更新路由请求: 调用方={}, routes={}, replace={}, 请求业务路由数={}, 请求路由hash={}, 请求路由样本={}, 写入前总路由数={}, 写入前业务路由数={}, 写入前路由hash={}",
           peer, requestSummary.total, request->replace(),
           requestSummary.business, requestSummary.hash, requestSummary.sample,
           beforeSummary.total, beforeSummary.business, beforeSummary.hash);
  if (request->replace() && request->routes_size() == 0) {
    LOG_WARNING("DataCenter 收到清空全部路由请求: 调用方={}, routes=0, replace=true, 写入前总路由数={}, 写入前业务路由数={}, 写入前路由hash={}",
                peer, beforeSummary.total, beforeSummary.business, beforeSummary.hash);
  }
  auto status = impl_->core.UpsertRoutes(*request);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 更新路由失败: 调用方={}, routes={}, replace={}, 原因={}",
              peer, request->routes_size(), request->replace(), status.error_message());
    return status;
  }
  status = impl_->saveStateLocked("更新路由接口 调用方=" + peer + ", routes=" + std::to_string(request->routes_size()) +
                                  ", replace=" + (request->replace() ? std::string("true") : std::string("false")));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 路由落盘失败: 调用方={}, routes={}, replace={}, 原因={}",
              peer, request->routes_size(), request->replace(), status.error_message());
    return status;
  }
  const auto afterSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  if (beforeSummary.total > 0 && afterSummary.total == 0) {
    LOG_WARNING("DataCenter 更新路由后路由被清空: 调用方={}, routes={}, replace={}, 请求路由hash={}, 写入前总路由数={}, 写入后总路由数={}, 写入前业务路由数={}, 写入后业务路由数={}, 写入前路由hash={}, 写入后路由hash={}",
                peer, requestSummary.total, request->replace(), requestSummary.hash,
                beforeSummary.total, afterSummary.total,
                beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  }
  LOG_INFO("DataCenter 已更新路由并按稳定连接主键归一化: 调用方={}, routes={}, replace={}, 请求业务路由数={}, 请求路由hash={}, 写入前总路由数={}, 写入后总路由数={}, 写入前业务路由数={}, 写入后业务路由数={}, 写入前路由hash={}, 写入后路由hash={}",
           peer, requestSummary.total, request->replace(),
           requestSummary.business, requestSummary.hash,
           beforeSummary.total, afterSummary.total,
           beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::DeleteRoutes(grpc::ServerContext* context, const DataCenterProto::DeleteRoutesRequest* request, DataCenterProto::Empty*) {
  const auto peer = contextPeer(context);
  if (request == nullptr) {
    LOG_ERROR("DataCenter DeleteRoutes 请求为空: 调用方={}", peer);
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  const auto requestSummary = summarizeRoutes(request->routes());
  const auto beforeSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  LOG_INFO("DataCenter 收到删除路由请求: 调用方={}, routes={}, 请求业务路由数={}, 请求路由hash={}, 请求路由样本={}, 写入前总路由数={}, 写入前业务路由数={}, 写入前路由hash={}",
           peer, requestSummary.total,
           requestSummary.business, requestSummary.hash, requestSummary.sample,
           beforeSummary.total, beforeSummary.business, beforeSummary.hash);
  auto status = impl_->core.DeleteRoutes(*request);
  if (!status.ok()) {
    LOG_ERROR("DataCenter 删除路由失败: 调用方={}, routes={}, 原因={}",
              peer, request->routes_size(), status.error_message());
    return status;
  }
  status = impl_->saveStateLocked("删除路由接口 调用方=" + peer + ", routes=" + std::to_string(request->routes_size()));
  if (!status.ok()) {
    LOG_ERROR("DataCenter 删除路由落盘失败: 调用方={}, routes={}, 原因={}",
              peer, request->routes_size(), status.error_message());
    return status;
  }
  const auto afterSummary = summarizeRoutes(impl_->core.DumpRoutesConfig().routes());
  if (beforeSummary.total > 0 && afterSummary.total == 0) {
    LOG_WARNING("DataCenter 删除路由后路由被清空: 调用方={}, routes={}, 请求路由hash={}, 写入前总路由数={}, 写入后总路由数={}, 写入前业务路由数={}, 写入后业务路由数={}, 写入前路由hash={}, 写入后路由hash={}",
                peer, requestSummary.total, requestSummary.hash,
                beforeSummary.total, afterSummary.total,
                beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  }
  LOG_INFO("DataCenter 已删除稳定连接主键匹配的路由: 调用方={}, routes={}, 请求业务路由数={}, 请求路由hash={}, 写入前总路由数={}, 写入后总路由数={}, 写入前业务路由数={}, 写入后业务路由数={}, 写入前路由hash={}, 写入后路由hash={}",
           peer, requestSummary.total,
           requestSummary.business, requestSummary.hash,
           beforeSummary.total, afterSummary.total,
           beforeSummary.business, afterSummary.business, beforeSummary.hash, afterSummary.hash);
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::ListRoutes(grpc::ServerContext* context, const DataCenterProto::ListRoutesRequest* request, DataCenterProto::ListRoutesResponse* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter ListRoutes 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    *response = impl_->core.ListRoutes(*request);
  }
  checkKnownRoutes(request->known_routes_sha256(), *response);
  mskdsp::display::PrepareResponse(context, *response, "DataCenter.ListRoutes");
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::QueryPage(grpc::ServerContext* context, const DataCenterProto::QueryPageRequest* request,
                                                DataCenterProto::QueryPageResponse* response) {
  if (!request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "分页请求或响应为空"};
  grpc::Status status;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    status = impl_->core.QueryPage(*request, response);
  }
  if (!status.ok()) {
    LOG_WARNING("DataCenter 分页查询失败，类别={}，原因={}", static_cast<int>(request->kind()), status.error_message());
    return status;
  }
  LOG_DEBUG("DataCenter 分页查询完成，类别={}，偏移={}，长度={}，匹配数={}，版本={}",
            static_cast<int>(request->kind()), request->offset(), request->limit(), response->total(), response->revision());
  mskdsp::display::PrepareResponse(context, *response, "DataCenter.QueryPage");
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::Publish(grpc::ServerContext*, const DataCenterProto::PublishRequest* request, DataCenterProto::Empty*) {
  if (request == nullptr) {
    LOG_ERROR("DataCenter Publish 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }

  LOG_DEBUG("DataCenter 收到点值发布: src_conn_id={}, src_tag={}, {}, 质量={}({}), 请求时间戳={}",
           request->conn_id(), request->tag(), formatPointValue(request->value()),
           static_cast<int>(request->quality()), formatQualityWithFlags(*request), request->ts_ms());

  std::vector<DataCenterProto::PointUpdate> updates;
  std::vector<Impl::Delivery> deliveries;
  size_t updateCount = 0;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto status = impl_->core.Publish(*request, &updates);
    if (!status.ok()) {
      LOG_ERROR("DataCenter 点值发布失败: src_conn_id={}, src_tag={}, {}, 质量={}({}), 请求时间戳={}, 原因={}",
                request->conn_id(), request->tag(), formatPointValue(request->value()),
                static_cast<int>(request->quality()), formatQualityWithFlags(*request), request->ts_ms(),
                status.error_message());
      return status;
    }
    updateCount = updates.size();
    if (updateCount == 0) {
      LOG_DEBUG("DataCenter 点值发布未匹配路由: src_conn_id={}, src_tag={}, {}, 质量={}({}), 请求时间戳={}",
               request->conn_id(), request->tag(), formatPointValue(request->value()),
               static_cast<int>(request->quality()), formatQualityWithFlags(*request), request->ts_ms());
    }
    deliveries.reserve(updates.size());
    for (const auto& update : updates) {
      auto subs = impl_->matchSubscribersLocked(update.dst_conn_id(), update.dst_tag());
      if (subs.empty()) {
        LOG_DEBUG("DataCenter 点值已路由但无订阅者: src_conn_id={}, src_tag={}, dst_conn_id={}, dst_tag={}, {}, 质量={}({}), 时间戳={}",
                 update.src_conn_id(), update.src_tag(), update.dst_conn_id(), update.dst_tag(),
                 formatPointValue(update.value()), static_cast<int>(update.quality()),
                 formatQualityWithFlags(update), update.ts_ms());
        continue;
      }
      LOG_DEBUG("DataCenter 点值转发: src_conn_id={}, src_tag={}, dst_conn_id={}, dst_tag={}, {}, 质量={}({}), 时间戳={}, 订阅者数={}",
               update.src_conn_id(), update.src_tag(), update.dst_conn_id(), update.dst_tag(),
               formatPointValue(update.value()), static_cast<int>(update.quality()),
               formatQualityWithFlags(update), update.ts_ms(), subs.size());
      deliveries.emplace_back(Impl::Delivery{.update = &update, .subscribers = std::move(subs)});
    }

    // 在保护 DataCenter 核心状态的同一把锁内完成入队，确保并发 Publish
    // 按核心处理顺序进入同一订阅者队列，避免解锁后投递顺序反转。
    for (const auto& delivery : deliveries) {
      for (const auto& sub : delivery.subscribers) {
        Impl::enqueue(sub, *delivery.update);
      }
    }
  }
  LOG_DEBUG("DataCenter 发布: conn_id={}, tag={}, 更新数={}, 投递数={}",
            request->conn_id(), request->tag(), updateCount, deliveries.size());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::ExecuteCommand(
    grpc::ServerContext* context,
    const DataCenterProto::ExecuteCommandRequest* request,
    DataCenterProto::ExecuteCommandResponse* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter ExecuteCommand 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  if (request->has_agvc_setpoint_spec()) {
    LOG_WARNING("DataCenter 拒绝普通同步命令携带上位机调节参数: src={}", formatEndpointForLog(request->src()));
    return {grpc::StatusCode::INVALID_ARGUMENT, "普通同步命令不允许携带上位机调节参数"};
  }
  return executeSynchronousCommand(context, request, response);
}

grpc::Status DataCenterGrpcServiceImpl::ExecuteAgvcSetpoint(
    grpc::ServerContext* context,
    const DataCenterProto::AgvcSetpointRequest* request,
    DataCenterProto::ExecuteCommandResponse* response) {
  if (!request || !response) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "上位机调节请求或响应为空"};
  }
  DataCenterProto::ExecuteCommandRequest command;
  auto status = DataCenterCore::PrepareAgvcSetpoint(*request, &command);
  if (!status.ok()) {
    LOG_WARNING("DataCenter 拒绝上位机调节: dst={}, request_id={}, 原因={}",
                formatEndpointForLog(request->dst()), request->request_id(), status.error_message());
    return status;
  }
  LOG_INFO("DataCenter 收到上位机调节: dst={}, 工程量={}, 增量={}, request_id={}",
           formatEndpointForLog(command.dst()), request->engineering_value_decimal(), request->spec().delta(), command.request_id());
  return executeSynchronousCommand(context, &command, response);
}

grpc::Status DataCenterGrpcServiceImpl::executeSynchronousCommand(
    grpc::ServerContext* context,
    const DataCenterProto::ExecuteCommandRequest* request,
    DataCenterProto::ExecuteCommandResponse* response) {
  const bool upperSetpoint = request->has_agvc_setpoint_spec();
  const auto now = std::chrono::system_clock::now();
  const auto upstreamDeadline = context == nullptr
                                    ? std::chrono::system_clock::time_point::max()
                                    : context->deadline();
  if (upstreamDeadline <= now) {
    LOG_WARNING("DataCenter 同步命令在路由前已超过上游截止时间");
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "DataCenter 同步命令已超过上游截止时间");
  }
  if (context != nullptr && context->IsCancelled()) {
    LOG_WARNING("DataCenter 同步命令在路由前已取消");
    return grpc::Status(grpc::StatusCode::CANCELLED,
                        "DataCenter 同步命令已取消");
  }

  LOG_INFO("DataCenter 收到同步命令: src={}, {}, 质量={}({}), 请求时间戳={}, request_id={}, timeout_ms={}",
           formatEndpointForLog(request->src()),
           formatPointValue(request->value()),
           static_cast<int>(request->quality()),
           formatQualityWithFlags(*request),
           request->ts_ms(),
           request->request_id(),
           request->timeout_ms());

  DataCenterProto::ExecuteCommandResponse routeResp;
  if (upperSetpoint) {
    // 仅受限入口能传入已校验的控制组目标，不依赖或修改任何源端路由。
    *routeResp.mutable_dst() = request->dst();
  } else {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto status = impl_->core.ResolveCommandRoute(*request, &routeResp);
    if (!status.ok()) {
      LOG_ERROR("DataCenter 同步命令路由解析失败: src={}, 原因={}", formatEndpointForLog(request->src()), status.error_message());
      return status;
    }
  }

  // 路由查询可能耗时；即使没有进入目标模块，也不能在调用方已经取消后
  // 把此前得到的无路由/歧义结果作为正常同步命令结果返回。
  const auto afterRoute = std::chrono::system_clock::now();
  if (upstreamDeadline <= afterRoute) {
    LOG_WARNING("DataCenter 同步命令在路由解析后已超过上游截止时间");
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "DataCenter 同步命令已超过上游截止时间");
  }
  if (context != nullptr && context->IsCancelled()) {
    LOG_WARNING("DataCenter 同步命令在路由解析后已取消");
    return grpc::Status(grpc::StatusCode::CANCELLED,
                        "DataCenter 同步命令已取消");
  }

  if (routeResp.status() != DataCenterProto::COMMAND_STATUS_UNSPECIFIED) {
    *response = routeResp;
    LOG_WARNING("DataCenter 同步命令未进入目标模块: src={}, status={}, reason={}",
                formatEndpointForLog(request->src()),
                static_cast<int>(response->status()),
                response->reason());
    return grpc::Status::OK;
  }

  std::shared_ptr<Impl::CommandLane> commandLane;
  uint64_t commandTicket = 0;
  const auto rejectStaleSetpointLocked = [&]() {
    if (!upperSetpoint || impl_->core.IsAgvcSetpointTargetCurrent(routeResp.dst())) return false;
    response->Clear();
    *response->mutable_dst() = routeResp.dst();
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
    response->set_reason("控制组连接或命令点已变化，请刷新控制组后重新确认");
    LOG_WARNING("DataCenter 上位机调节目标已失效，未转发: dst={}, request_id={}",
                formatEndpointForLog(routeResp.dst()), request->request_id());
    return true;
  };
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (rejectStaleSetpointLocked()) return grpc::Status::OK;
    commandLane = impl_->getCommandLane(routeResp.dst());
    // 在核心锁保护下领取序号，避免同一目标连接的并发命令发生顺序反转。
    commandTicket = Impl::reserveCommandTicket(commandLane);
  }
  Impl::CommandLease commandLease;
  auto commandWaitStatus = Impl::waitCommandTicket(
      commandLane, commandTicket, context, upstreamDeadline, &commandLease);
  if (!commandWaitStatus.ok()) {
    LOG_WARNING("DataCenter 同步命令等待目标连接顺序号失败: src={}, dst={}, ticket={}, 原因={}",
                formatEndpointForLog(request->src()),
                formatEndpointForLog(routeResp.dst()),
                commandTicket,
                commandWaitStatus.error_message());
    return commandWaitStatus;
  }
  LOG_DEBUG("DataCenter 同步命令取得目标连接顺序号: src={}, dst={}, ticket={}",
            formatEndpointForLog(request->src()),
            formatEndpointForLog(routeResp.dst()),
            commandTicket);

  const auto beforeTargetNow = std::chrono::system_clock::now();
  if (upstreamDeadline <= beforeTargetNow) {
    LOG_WARNING("DataCenter 同步命令在调用目标模块前已超过上游截止时间: dst={}",
                formatEndpointForLog(routeResp.dst()));
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "DataCenter 同步命令已超过上游截止时间");
  }
  if (context != nullptr && context->IsCancelled()) {
    LOG_WARNING("DataCenter 同步命令在调用目标模块前已取消: dst={}",
                formatEndpointForLog(routeResp.dst()));
    return grpc::Status(grpc::StatusCode::CANCELLED,
                        "DataCenter 同步命令已取消");
  }

  auto targetReq = *request;
  DataCenterProto::Quality quality;
  auto qualityStatus = detail::NormalizeQuality(targetReq, &quality);
  if (!qualityStatus.ok()) {
    return qualityStatus;
  }
  targetReq.set_quality(quality);
  LOG_DEBUG("DataCenter 同步命令品质已归一并保留明细: 摘要={}({})",
            static_cast<int>(targetReq.quality()), formatQualityWithFlags(targetReq));
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (rejectStaleSetpointLocked()) return grpc::Status::OK;
    if (!upperSetpoint) {
      auto sourceStatus = impl_->core.ResolveSourceEndpoint(request->src(), targetReq.mutable_src());
      if (!sourceStatus.ok()) {
        LOG_ERROR("DataCenter 同步命令源端点补全失败: src={}, 原因={}",
                  formatEndpointForLog(request->src()), sourceStatus.error_message());
        return sourceStatus;
      }
    }
  }
  *targetReq.mutable_dst() = routeResp.dst();
  auto address = buildModuleUnixSocketAddress(routeResp.dst().module_name());
  auto channel = grpc::CreateChannel(address, grpc::InsecureChannelCredentials());
  auto stub = DataCenterProto::CommandExecutor::NewStub(channel);

  grpc::ClientContext targetContext;
  const auto timeoutMs = request->timeout_ms() == 0 ? 1500u : request->timeout_ms();
  const auto requestDeadline = std::chrono::system_clock::now() +
                               std::chrono::milliseconds(timeoutMs);
  const auto targetDeadline = std::min(upstreamDeadline, requestDeadline);
  targetContext.set_deadline(targetDeadline);

  // 将上游取消传播到目标模块，确保 IEC61850 控制不会在调用方退出后继续执行。
  std::atomic_bool upstreamCancelled{false};
  std::jthread cancellationWatcher;
  if (context != nullptr) {
    cancellationWatcher = std::jthread(
        [context, &targetContext, &upstreamCancelled](std::stop_token stopToken) {
          while (!stopToken.stop_requested()) {
            if (context->IsCancelled()) {
              upstreamCancelled.store(true, std::memory_order_release);
              targetContext.TryCancel();
              return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        });
  }

  DataCenterProto::ExecuteCommandResponse targetResp;
  // 旧模块会忽略新增参数，不能让上位机调节落到普通命令入口。
  auto status = upperSetpoint ? stub->ExecuteBoundAgvcSetpoint(&targetContext, targetReq, &targetResp)
                              : stub->ExecuteCommand(&targetContext, targetReq, &targetResp);
  cancellationWatcher.request_stop();
  if (cancellationWatcher.joinable()) {
    cancellationWatcher.join();
  }

  const auto completionNow = std::chrono::system_clock::now();
  if (upstreamDeadline <= completionNow) {
    LOG_WARNING("DataCenter 同步命令在目标模块返回前已超过上游截止时间: dst={}",
                formatEndpointForLog(routeResp.dst()));
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "DataCenter 同步命令已超过上游截止时间");
  }
  if (upstreamCancelled.load(std::memory_order_acquire) ||
      (context != nullptr && context->IsCancelled())) {
    LOG_WARNING("DataCenter 同步命令在目标模块返回前已取消: dst={}",
                formatEndpointForLog(routeResp.dst()));
    return grpc::Status(grpc::StatusCode::CANCELLED,
                        "DataCenter 同步命令已取消");
  }

  if (!status.ok()) {
    response->Clear();
    *response->mutable_dst() = routeResp.dst();
    if (upperSetpoint && status.error_code() == grpc::StatusCode::UNIMPLEMENTED) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reason("当前控制模块不支持上位机远方调节，请升级 " + routeResp.dst().module_name() + " 模块");
      LOG_WARNING("DataCenter 目标模块不支持上位机调节，未回退到普通命令: dst={}, request_id={}",
                  formatEndpointForLog(routeResp.dst()), request->request_id());
      return grpc::Status::OK;
    }
    if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
      response->set_status(DataCenterProto::COMMAND_TIMEOUT);
      response->set_reason("目标模块同步命令执行超时");
    } else if (status.error_code() == grpc::StatusCode::UNIMPLEMENTED ||
               status.error_code() == grpc::StatusCode::UNAVAILABLE) {
      response->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
      response->set_reason("目标模块同步命令服务不可用: " + status.error_message());
    } else {
      response->set_status(DataCenterProto::COMMAND_INTERNAL_ERROR);
      response->set_reason("目标模块同步命令执行失败: " + status.error_message());
    }
    LOG_ERROR("DataCenter 同步命令调用目标模块失败: dst={}, 地址={}, grpc_code={}, 原因={}",
              formatEndpointForLog(routeResp.dst()),
              address,
              static_cast<int>(status.error_code()),
              status.error_message());
    return grpc::Status::OK;
  }

  if (upperSetpoint && targetResp.status() == DataCenterProto::COMMAND_ACCEPTED &&
      (targetResp.dst().module_name() != routeResp.dst().module_name() || targetResp.dst().conn_name() != routeResp.dst().conn_name() ||
       targetResp.dst().conn_id() != routeResp.dst().conn_id() || targetResp.dst().tag() != routeResp.dst().tag())) {
    LOG_ERROR("DataCenter 上位机调节回执目标不一致: 请求={}, 回执={}, request_id={}",
              formatEndpointForLog(routeResp.dst()), formatEndpointForLog(targetResp.dst()), request->request_id());
    targetResp.Clear();
    targetResp.set_status(DataCenterProto::COMMAND_INTERNAL_ERROR);
    targetResp.set_reason("上位机调节回执与请求目标不一致，结果未确认");
  }
  if (!targetResp.has_dst()) {
    *targetResp.mutable_dst() = routeResp.dst();
  }
  if (targetResp.status() == DataCenterProto::COMMAND_STATUS_UNSPECIFIED) {
    targetResp.set_status(DataCenterProto::COMMAND_INTERNAL_ERROR);
    targetResp.set_reason("目标模块返回空命令状态");
  }

  if (targetResp.status() == DataCenterProto::COMMAND_ACCEPTED) {
    if (upstreamCancelled.load(std::memory_order_acquire) ||
        (context != nullptr && context->IsCancelled())) {
      LOG_WARNING("DataCenter 同步命令已取消，不写入已接受命令缓存: dst={}",
                  formatEndpointForLog(routeResp.dst()));
      return grpc::Status(grpc::StatusCode::CANCELLED,
                          "DataCenter 同步命令已取消");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto storeStatus = impl_->core.StoreAcceptedCommand(targetReq, routeResp.dst());
    if (!storeStatus.ok()) {
      targetResp.set_status(DataCenterProto::COMMAND_INTERNAL_ERROR);
      targetResp.set_reason((upperSetpoint ? "控制组已接受调节但写入最新值缓存失败: " : "同步命令已执行但写入最新值缓存失败: ") +
                            storeStatus.error_message());
      LOG_ERROR("DataCenter 同步命令写入最新值缓存失败: dst={}, 原因={}",
                formatEndpointForLog(routeResp.dst()),
                storeStatus.error_message());
    }
  }

  *response = targetResp;
  LOG_INFO("DataCenter 同步命令完成: src={}, dst={}, status={}, reject_code={}, reason={}, request_id={}",
           formatEndpointForLog(request->src()),
           formatEndpointForLog(response->dst()),
           static_cast<int>(response->status()),
           static_cast<int>(response->reject_code()),
           response->reason(), request->request_id());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::BatchPublish(grpc::ServerContext*, const DataCenterProto::BatchPublishRequest* request, DataCenterProto::Empty*) {
  if (request == nullptr) {
    LOG_ERROR("DataCenter BatchPublish 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }

  LOG_DEBUG("DataCenter 收到批量点值发布: 点数={}", request->points_size());

  struct SrcKey {
    uint32_t connId{};
    std::string tag;
    bool operator==(const SrcKey& other) const { return connId == other.connId && tag == other.tag; }
  };
  struct SrcKeyHash {
    size_t operator()(const SrcKey& key) const noexcept {
      size_t h1 = std::hash<uint32_t>{}(key.connId);
      size_t h2 = std::hash<std::string>{}(key.tag);
      return h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
    }
  };

  std::vector<DataCenterProto::PointUpdate> updates;
  std::vector<Impl::Delivery> deliveries;
  size_t updateCount = 0;
  std::unordered_map<SrcKey, size_t, SrcKeyHash> updateCountBySrc;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto status = impl_->core.BatchPublish(*request, &updates);
    if (!status.ok()) {
      LOG_ERROR("DataCenter 批量点值发布失败: 点数={}, 原因={}", request->points_size(), status.error_message());
      return status;
    }
    updateCount = updates.size();
    updateCountBySrc.reserve(updates.size());
    deliveries.reserve(updates.size());
    for (const auto& update : updates) {
      ++updateCountBySrc[SrcKey{update.src_conn_id(), update.src_tag()}];
      auto subs = impl_->matchSubscribersLocked(update.dst_conn_id(), update.dst_tag());
      if (subs.empty()) {
        LOG_DEBUG("DataCenter 点值已路由但无订阅者: src_conn_id={}, src_tag={}, dst_conn_id={}, dst_tag={}, {}, 质量={}({}), 时间戳={}",
                 update.src_conn_id(), update.src_tag(), update.dst_conn_id(), update.dst_tag(),
                 formatPointValue(update.value()), static_cast<int>(update.quality()),
                 formatQualityWithFlags(update), update.ts_ms());
        continue;
      }
      LOG_DEBUG("DataCenter 点值转发: src_conn_id={}, src_tag={}, dst_conn_id={}, dst_tag={}, {}, 质量={}({}), 时间戳={}, 订阅者数={}",
               update.src_conn_id(), update.src_tag(), update.dst_conn_id(), update.dst_tag(),
               formatPointValue(update.value()), static_cast<int>(update.quality()),
               formatQualityWithFlags(update), update.ts_ms(), subs.size());
      deliveries.emplace_back(Impl::Delivery{.update = &update, .subscribers = std::move(subs)});
    }

    // 批量发布同样在核心锁内完成订阅队列入队，保持与单点发布一致的 FIFO 语义。
    for (const auto& delivery : deliveries) {
      for (const auto& sub : delivery.subscribers) {
        Impl::enqueue(sub, *delivery.update);
      }
    }
  }

  size_t noRouteCount = 0;
  for (const auto& point : request->points()) {
    SrcKey key{point.conn_id(), point.tag()};
    if (!updateCountBySrc.contains(key)) {
      ++noRouteCount;
      LOG_DEBUG("DataCenter 点值发布未匹配路由: src_conn_id={}, src_tag={}, {}, 质量={}({}), 请求时间戳={}",
               point.conn_id(), point.tag(), formatPointValue(point.value()),
               static_cast<int>(point.quality()), formatQualityWithFlags(point), point.ts_ms());
    }
  }

  LOG_INFO("DataCenter 批量发布完成: 点数={}, 更新数={}, 投递数={}, 未匹配路由点数={}",
           request->points_size(), updateCount, deliveries.size(), noRouteCount);
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::GetSourceLatest(
    grpc::ServerContext* context,
    const DataCenterProto::GetSourceLatestRequest* request,
    DataCenterProto::GetSourceLatestResponse* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter GetSourceLatest 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }

  grpc::Status status;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    status = impl_->core.GetSourceLatest(*request, response);
  }
  if (!status.ok()) {
    LOG_ERROR("DataCenter 获取源端最新值失败: conn_id={}, tags={}, 原因={}",
              request->conn_id(), request->tags_size(), status.error_message());
    return status;
  }
  LOG_DEBUG("DataCenter 已获取源端最新值: conn_id={}, tags={}, updates={}",
            request->conn_id(), request->tags_size(), response->updates_size());
  mskdsp::display::PrepareResponse(context, *response, "DataCenter.GetSourceLatest");
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::GetLatest(grpc::ServerContext* context, const DataCenterProto::GetLatestRequest* request, DataCenterProto::GetLatestResponse* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter GetLatest 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  grpc::Status status;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    status = impl_->core.GetLatest(*request, response);
  }
  if (status.ok()) mskdsp::display::PrepareResponse(context, *response, "DataCenter.GetLatest");
  return status;
}

grpc::Status DataCenterGrpcServiceImpl::ReadVisiblePoints(
    grpc::ServerContext* context, const DataCenterProto::ReadVisiblePointsRequest* request,
    DataCenterProto::ReadVisiblePointsResponse* response) {
  if (!request || !response) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "可见点读取请求或响应为空"};
  }
  const auto status = impl_->visibleViews.Read(*request, response, impl_->core, impl_->mu);
  if (!status.ok()) {
    LOG_WARNING("DataCenter 可见点读取失败: 连接={}, 目的端={}, 标签数={}, 原因={}",
                request->conn_id(), request->destination(), request->tags_size(), status.error_message());
    return status;
  }
  LOG_DEBUG("DataCenter 可见点读取完成: 连接={}, 目的端={}, 首次={}, 变更数={}, 时间数={}, 要求重置={}",
            request->conn_id(), request->destination(), request->cursor().empty(),
            response->changes_size(), response->times_size(), response->reset_required());
  mskdsp::display::PrepareResponse(context, *response, "DataCenter.ReadVisiblePoints");
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::GetThroughputSnapshot(
    grpc::ServerContext*, const DataCenterProto::Empty* request, DataCenterProto::ThroughputSnapshot* response) {
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DataCenter GetThroughputSnapshot 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  *response = impl_->core.GetThroughputSnapshot();
  LOG_DEBUG("DataCenter 已返回吞吐量快照: samples={}, current_points_per_second={}, peak_points_per_second={}",
            response->samples_size(), response->current_points_per_second(), response->peak_points_per_second());
  return grpc::Status::OK;
}

grpc::Status DataCenterGrpcServiceImpl::Subscribe(grpc::ServerContext* context, const DataCenterProto::SubscribeRequest* request, grpc::ServerWriter<DataCenterProto::PointUpdate>* writer) {
  if (context == nullptr || request == nullptr || writer == nullptr) {
    LOG_ERROR("DataCenter Subscribe 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "context/request/writer 为空");
  }
  if (request->conn_id() == 0) {
    LOG_ERROR("DataCenter Subscribe 参数缺失: conn_id");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }

  auto subscriber = std::make_shared<Impl::Subscriber>();
  subscriber->connId = request->conn_id();
  for (const auto& tag : request->tags()) {
    if (tag.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags 包含空字符串");
    }
    subscriber->tagsFilter.emplace(tag);
  }

  std::vector<DataCenterProto::PointUpdate> snapshot;
  const auto tagsCount = request->tags_size();
  const auto snapshotEnabled = request->snapshot();
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    subscriber->id = ++impl_->nextSubscriberId;
    impl_->subscribersByConn[subscriber->connId].emplace(subscriber->id, subscriber);

    if (request->snapshot()) {
      DataCenterProto::GetLatestRequest latestReq;
      latestReq.set_conn_id(subscriber->connId);
      for (const auto& tag : request->tags()) {
        latestReq.add_tags(tag);
      }
      DataCenterProto::GetLatestResponse latestResp;
      auto status = impl_->core.GetLatest(latestReq, &latestResp);
      if (!status.ok()) {
        auto it = impl_->subscribersByConn.find(subscriber->connId);
        if (it != impl_->subscribersByConn.end()) {
          it->second.erase(subscriber->id);
          if (it->second.empty()) {
            impl_->subscribersByConn.erase(it);
          }
        }
        LOG_ERROR("DataCenter Subscribe 获取快照失败: conn_id={}, subscriber_id={}, 原因={}",
                  subscriber->connId, subscriber->id, status.error_message());
        return status;
      }
      snapshot.reserve(static_cast<size_t>(latestResp.updates_size()));
      for (const auto& update : latestResp.updates()) {
        snapshot.emplace_back(update);
      }
    }
  }
  LOG_INFO("DataCenter Subscribe 开始: conn_id={}, tags={}, snapshot={}, subscriber_id={}",
           subscriber->connId, tagsCount, snapshotEnabled, subscriber->id);

  auto markClosed = [&subscriber]() {
    {
      std::lock_guard<std::mutex> lock(subscriber->mu);
      subscriber->closed = true;
    }
    subscriber->cv.notify_all();
  };

  // 等待订阅投递期间路由或设点可能已变化。只复核关联数据，网络写入不持有核心锁和订阅锁。
  const auto writeUpdate = [this, writer](DataCenterProto::PointUpdate& update) {
    if (update.has_agc_dispatch() || update.has_agc_feedback()) {
      std::lock_guard<std::mutex> lock(impl_->mu);
      if (!impl_->core.PrepareAgcDelivery(update)) return true;
    }
    return writer->Write(update);
  };
  for (auto& update : snapshot) {
    if (context->IsCancelled()) {
      break;
    }
    if (!writeUpdate(update)) {
      break;
    }
  }

  while (!context->IsCancelled()) {
    DataCenterProto::PointUpdate update;
    {
      std::unique_lock<std::mutex> lock(subscriber->mu);
      subscriber->cv.wait_for(lock, Impl::kSubscriberWaitTimeout, [&subscriber]() { return subscriber->closed || !subscriber->queue.empty(); });
      if (subscriber->closed) {
        break;
      }
      if (subscriber->queue.empty()) {
        continue;
      }
      update = std::move(subscriber->queue.front());
      subscriber->queue.pop_front();
    }
    if (!writeUpdate(update)) {
      break;
    }
  }

  // 统一按 impl_->mu -> subscriber->mu 的顺序收尾，避免与 DeleteConnection
  // 持有核心锁关闭订阅时形成锁顺序反转。
  impl_->removeSubscriber(subscriber->connId, subscriber->id);
  markClosed();
  uint64_t dropped = 0;
  {
    std::lock_guard<std::mutex> lock(subscriber->mu);
    dropped = subscriber->dropped;
  }
  LOG_INFO("DataCenter Subscribe 结束: conn_id={}, subscriber_id={}, dropped={}",
           subscriber->connId, subscriber->id, dropped);
  return grpc::Status::OK;
}
}  // namespace DataCenter
