#include "IEC104LinkManager.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <format>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <time.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.h"
#include "IEC104LibInfo.h"
#include "IEC104ReportPolicy.hpp"
#include "IEC104FixedValue.hpp"
#include "IEC104SoeStore.h"
#include "ThreadUtil.hpp"
#include "mskdsp/Decimal20.hpp"

namespace IEC104 {
namespace {
constexpr uint8_t kIec104QualityGood = 0x00;
constexpr uint8_t kIec104QualityInvalid = 0x80;
constexpr uint32_t kSynchronousCommandTimeoutMs = 8000;

constexpr uint8_t kCotSpontaneous = 3;

int64_t currentTimestampMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

DataCenterProto::Quality toDataCenterQuality(uint8_t qds) {
  if ((qds & kIec104QualityInvalid) != 0) {
    return DataCenterProto::QUALITY_BAD;
  }
  if (qds == 0) {
    return DataCenterProto::QUALITY_GOOD;
  }
  return DataCenterProto::QUALITY_UNCERTAIN;
}

bool applyScale(double raw,
                const mskdsp::numeric::Decimal20& scale,
                const mskdsp::numeric::Decimal20& offset,
                mskdsp::numeric::Decimal20* out) {
  if (out == nullptr) {
    return false;
  }
  // IEC104 遥测和遥调使用 short float，先按实际协议精度进入业务计算。
  auto rawDecimal =
      mskdsp::numeric::Decimal20::FromFloat(static_cast<float>(raw));
  if (!rawDecimal) {
    return false;
  }
  auto engineering =
      mskdsp::numeric::ApplyEngineering(*rawDecimal, scale, offset);
  if (!engineering) {
    return false;
  }
  *out = *engineering;
  return true;
}

bool reverseScale(const mskdsp::numeric::Decimal20& engineering,
                  const mskdsp::numeric::Decimal20& scale,
                  const mskdsp::numeric::Decimal20& offset,
                  double* out) {
  if (out == nullptr) {
    return false;
  }
  auto raw =
      mskdsp::numeric::ReverseEngineering(engineering, scale, offset);
  if (!raw) {
    return false;
  }
  // 在 ASDU 边界完成 binary32 范围检查和量化，线格式仍保持 short float。
  auto boundary = raw->ToFloat();
  if (!boundary) {
    return false;
  }
  *out = static_cast<double>(*boundary);
  return true;
}

bool isValidSimulationFloat(double value) {
  return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
}

bool shouldReport(const mskdsp::numeric::Decimal20& value,
                  const mskdsp::numeric::Decimal20& deadband,
                  const std::optional<mskdsp::numeric::Decimal20>& last) {
  if (deadband <= mskdsp::numeric::Decimal20{} || !last.has_value()) {
    return true;
  }
  return mskdsp::numeric::ShouldReport(value, *last, deadband);
}

bool pointValueToDecimal(const DataCenterProto::PointValue& v,
                         mskdsp::numeric::Decimal20* out) {
  if (out == nullptr) {
    return false;
  }
  switch (v.kind_case()) {
  case DataCenterProto::PointValue::kDoubleValue: {
    auto value = mskdsp::numeric::Decimal20::FromDouble(v.double_value());
    if (value) {
      *out = *value;
    }
    return value.has_value();
  }
  case DataCenterProto::PointValue::kIntValue: {
    auto value = mskdsp::numeric::Decimal20::FromInt64(v.int_value());
    if (value) {
      *out = *value;
    }
    return value.has_value();
  }
  case DataCenterProto::PointValue::kBoolValue: {
    auto value =
        mskdsp::numeric::Decimal20::FromInt64(v.bool_value() ? 1 : 0);
    if (value) {
      *out = *value;
    }
    return value.has_value();
  }
  case DataCenterProto::PointValue::kDecimalValue: {
    auto value = mskdsp::numeric::Decimal20::Parse(v.decimal_value());
    if (value) {
      *out = *value;
    }
    return value.has_value();
  }
  default:
    return false;
  }
}

bool pointValueToBool(const DataCenterProto::PointValue& v, bool* out) {
  if (out == nullptr) {
    return false;
  }
  switch (v.kind_case()) {
  case DataCenterProto::PointValue::kBoolValue:
    *out = v.bool_value();
    return true;
  case DataCenterProto::PointValue::kIntValue:
    *out = (v.int_value() != 0);
    return true;
  case DataCenterProto::PointValue::kDoubleValue:
    *out = (v.double_value() != 0.0);
    return true;
  case DataCenterProto::PointValue::kDecimalValue: {
    auto decimal = mskdsp::numeric::Decimal20::Parse(v.decimal_value());
    if (!decimal) {
      return false;
    }
    *out = !decimal->IsZero();
    return true;
  }
  default:
    return false;
  }
}

bool pointValueToDoubleControl(const DataCenterProto::PointValue& value, uint8_t* out) {
  if (out == nullptr) {
    return false;
  }
  switch (value.kind_case()) {
  case DataCenterProto::PointValue::kIntValue:
    if (value.int_value() != 1 && value.int_value() != 2) {
      return false;
    }
    *out = static_cast<uint8_t>(value.int_value());
    return true;
  case DataCenterProto::PointValue::kBoolValue:
    *out = value.bool_value() ? 2 : 1;
    return true;
  default:
    return false;
  }
}

grpc::Status makeNotFound(const std::string& connName) {
  return grpc::Status(grpc::StatusCode::NOT_FOUND, std::format("未找到链路: {}", connName));
}

const char* commandStatusToString(DataCenterProto::CommandStatus status) {
  switch (status) {
  case DataCenterProto::COMMAND_ACCEPTED:
    return "已接受";
  case DataCenterProto::COMMAND_REJECTED:
    return "已拒绝";
  case DataCenterProto::COMMAND_NO_ROUTE:
    return "无路由";
  case DataCenterProto::COMMAND_AMBIGUOUS_ROUTE:
    return "多路由";
  case DataCenterProto::COMMAND_TARGET_UNAVAILABLE:
    return "目标不可用";
  case DataCenterProto::COMMAND_TIMEOUT:
    return "超时";
  case DataCenterProto::COMMAND_INTERNAL_ERROR:
    return "内部错误";
  case DataCenterProto::COMMAND_STATUS_UNSPECIFIED:
  default:
    return "未指定";
  }
}

CommandResult rejectCommand(std::string reason) {
  CommandResult result;
  result.accepted = false;
  result.reason = std::move(reason);
  return result;
}
}  // namespace

std::optional<PointValue> LinkManager::reportSinglePointLocked(
    LinkRuntime& link, const PointTable::Point& point, const PointValue& value,
    DataCenterProto::Quality quality, std::optional<uint8_t> wireQuality, bool inSnapshot) {
  auto& baselines = link.lastReportedSingleByTag;
  auto [baseline, first] = baselines.try_emplace(point.tag);
  const bool changed = !first && detail::SinglePointChanged(value.boolValue, baseline->second);
  if (first) {
    LOG_DEBUG("IEC104 建立遥信变位基线: conn_name={}, tag={}, ioa={}, 状态={}",
              link.config.conn_name(), point.tag, point.ioa, value.boolValue ? "合" : "分");
  }
  baseline->second = detail::LastReportedSinglePoint{value.boolValue, quality, wireQuality};

  auto& failed = link.singleReports->failedSoe;
  if (!changed) {
    // 同值不重复发送普通变位。此前落盘失败时仅重试原 SOE，保留变位时标和品质。
    const auto retry = failed.find(value.ioa);
    if (point.soeEnabled && retry != failed.end() && retry->second.boolValue == value.boolValue) {
      return retry->second;
    }
    return std::nullopt;
  }

  // 逐次发送，避免同一 IOA 在合包窗口内连续分合时被去重。模拟快照已含普通遥信。
  if (!inSnapshot) {
    link.transport->SendPointValuesWithoutTime({value}, kCotSpontaneous, true);
  }
  LOG_DEBUG("IEC104 遥信变位: conn_name={}, tag={}, ioa={}, 状态={}, 模拟快照={}, 开启SOE={}, 品质=0x{:02X}",
            link.config.conn_name(), point.tag, value.ioa, value.boolValue ? "合" : "分",
            inSnapshot, point.soeEnabled, static_cast<int>(value.quality));
  if (failed.erase(value.ioa) != 0) {
    LOG_WARNING("IEC104 上次 SOE 未能落盘，当前点已再次变位: conn_name={}, ioa={}",
                link.config.conn_name(), value.ioa);
  }
  if (!point.soeEnabled) {
    return std::nullopt;
  }
  return value;
}

void LinkManager::storeAndSendSoe(const std::string& connName, PointValue value,
                                  SinglePointReports& reports, uint64_t replayGeneration) {
  if (value.tsMs <= 0) {
    value.tsMs = currentTimestampMs();
    LOG_WARNING("IEC104 SOE 缺少有效时标，使用当前时间: conn_name={}, ioa={}, ts_ms={}",
                connName, value.ioa, value.tsMs);
  }

  SoeEvent event;
  event.value = value;
  if (soeStore_) {
    SoeAppendResult result;
    auto status = soeStore_->Append(connName, value.ioa, value.boolValue, value.tsMs, value.quality,
                                    &result, replayGeneration);
    if (!status.ok()) {
      reports.failedSoe[value.ioa] = value;
      LOG_ERROR("IEC104 SOE 落盘失败，等待该点同值更新重试: conn_name={}, ioa={}, ts_ms={}, 原因={}",
                connName, value.ioa, value.tsMs, status.error_message());
      return;
    }
    reports.failedSoe.erase(value.ioa);
    event.eventSequence = result.record.eventSequence;
  } else {
    // 未配置数据库的内存链路仍按类型 30 发送，序号仅用于当前链路的会话去重。
    event.eventSequence = ++reports.volatileSequence;
    LOG_WARNING("IEC104 未启用 SOE 持久化，仅实时上送: conn_name={}, ioa={}", connName, value.ioa);
  }

  std::lock_guard lock(mu_);
  const auto it = linksByName_.find(connName);
  if (it == linksByName_.end() || it->second.singleReports.get() != &reports || !it->second.transport) {
    return;
  }
  it->second.transport->SendSoe(event);
  LOG_DEBUG("IEC104 SOE 已提交发送: conn_name={}, event_seq={}, ioa={}, 状态={}, ts_ms={}, 品质={}, 补传批次={}",
            connName, event.eventSequence, value.ioa, value.boolValue ? "合" : "分", value.tsMs,
            value.quality, replayGeneration);
}

void LinkManager::detachDataCenterSubscribeLocked(LinkRuntime* link, SubscribeShutdown* out) {
  if (link == nullptr || out == nullptr) {
    return;
  }
  if (link->dcSubscribeThread.joinable() || link->dcSubscribeContext) {
    LOG_INFO("IEC104 摘出 DataCenter 订阅，待锁外停止: conn_name={}", link->config.conn_name());
  }
  out->connName = link->config.conn_name();
  out->kind = "DataCenter 订阅";
  // 只摘出，不在此处 request_stop()/join()：订阅线程的运行期回调会反向获取 mu_，
  // 持锁 join 会死锁；真正的停止由 SubscribeShutdown 在锁外完成。
  out->thread = std::move(link->dcSubscribeThread);
  out->context = std::move(link->dcSubscribeContext);
}

void LinkManager::startDataCenterSubscribeLocked(const std::string& connName, LinkRuntime* link) {
  if (link == nullptr || !isSlaveStation(link->config) || !link->transport) {
    return;
  }
  // 上一轮订阅线程已由 StartLink 在锁内摘出、锁外停止，这里直接启动新的订阅。

  auto tags = link->pointTable.Tags();
  std::unordered_map<std::string, PointTable::Point> metaByTag;
  metaByTag.reserve(tags.size());
  for (const auto& tag : tags) {
    auto p = link->pointTable.FindByTag(tag);
    if (p) {
      metaByTag.emplace(tag, *p);
    }
  }

  auto* transport = link->transport.get();
  auto connId = link->connId;
  const auto replayGeneration = link->config.soe_replay_enabled() ? link->soeReplayGeneration : 0;

  LOG_INFO("IEC104 启动 DataCenter 订阅: conn_name={}, conn_id={}, tags={}", connName, connId, tags.size());

  link->dcSubscribeContext = std::make_shared<grpc::ClientContext>();
  auto ctx = link->dcSubscribeContext;

  link->dcSubscribeThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [this, connName, ctx, connId, tags, metaByTag, transport, replayGeneration,
       reports = link->singleReports](std::stop_token st) {
    std::stop_callback cb(st, [&ctx]() { ctx->TryCancel(); });
    // 自动恢复后可能立即退出，尚未调度到的线程无需再创建订阅。
    if (st.stop_requested()) {
      return;
    }

    auto reader = dataCenter_.Subscribe(ctx.get(), connId, tags, false);
    if (!reader) {
      LOG_ERROR("IEC104 创建 DataCenter 订阅失败: conn_name={}, conn_id={}, tags={}", connName, connId, tags.size());
      return;
    }

    std::unordered_map<std::string, detail::LastReportedTelemetry> lastSentByTag;
    lastSentByTag.reserve(metaByTag.size());
    DataCenterProto::PointUpdate update;
    while (!st.stop_requested() && reader->Read(&update)) {
      auto it = metaByTag.find(update.dst_tag());
      if (it == metaByTag.end()) {
        continue;
      }
      if (const auto fixed = detail::MakeFixedPointValue(it->second, currentTimestampMs())) {
        // 固定遥信由快照上送，源状态改变时对外固定值没有变位。
        if (fixed->type == IEC104Proto::POINT_TYPE_FLOAT) {
          transport->SendPointValue(*fixed, kCotSpontaneous);
        }
        LOG_DEBUG("IEC104 实时更新使用逐点固定报文值: conn_name={}, tag={}, ioa={}",
                  connName, update.dst_tag(), fixed->ioa);
        continue;
      }
      if (it->second.type == IEC104Proto::POINT_TYPE_FLOAT) {
        if (isSimulationValueActive(connName, update.dst_tag())) {
          LOG_DEBUG("IEC104 当前 Tag 存在模拟值，忽略 DataCenter 实时值: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        mskdsp::numeric::Decimal20 value;
        if (!pointValueToDecimal(update.value(), &value)) {
          LOG_DEBUG("IEC104 遥测点值类型不匹配: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        std::optional<detail::LastReportedTelemetry> last;
        auto lastIt = lastSentByTag.find(update.dst_tag());
        if (lastIt != lastSentByTag.end()) {
          last = lastIt->second;
        }
        const auto wireQuality = detail::ExplicitWireQuality(update, detail::kMeasuredValueQualityMask);
        if (!detail::ShouldReportTelemetry(value, it->second.deadband, update.quality(), update.ts_ms(), last, wireQuality)) {
          LOG_DEBUG("IEC104 死区过滤上送: conn_name={}, tag={}, value={}, last={}, 品质={}, ts_ms={}, 死区={}",
                    connName,
                    update.dst_tag(),
                    value.ToString(),
                    last->value.ToString(),
                    static_cast<int>(update.quality()),
                    update.ts_ms(),
                    it->second.deadband.ToString());
          continue;
        }
        double rawValue = 0;
        if (!reverseScale(value, it->second.scale, it->second.offset, &rawValue)) {
          LOG_WARNING("IEC104 点值反向缩放失败: conn_name={}, tag={}, value={}",
                      connName, update.dst_tag(), value.ToString());
          continue;
        }
        PointValue pv;
        pv.ioa = it->second.ioa;
        pv.type = IEC104Proto::POINT_TYPE_FLOAT;
        pv.doubleValue = rawValue;
        pv.quality = detail::WireQuality(update.quality(), wireQuality);
        pv.tsMs = update.ts_ms();
        transport->SendPointValue(pv, kCotSpontaneous);
        lastSentByTag[update.dst_tag()] = detail::LastReportedTelemetry{
            .value = value,
            .quality = update.quality(),
            .tsMs = update.ts_ms(),
            .wireQuality = wireQuality,
        };
      } else if (it->second.type == IEC104Proto::POINT_TYPE_SINGLE &&
                 it->second.businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION) {
        PointValue pv;
        if (!pointValueToBool(update.value(), &pv.boolValue)) {
          LOG_DEBUG("IEC104 单点点值类型不匹配: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        const auto wireQuality = detail::ExplicitWireQuality(update, detail::kSinglePointQualityMask);
        pv.ioa = it->second.ioa;
        pv.type = IEC104Proto::POINT_TYPE_SINGLE;
        pv.quality = detail::WireQuality(update.quality(), wireQuality);
        pv.tsMs = update.ts_ms();

        std::lock_guard reportLock(reports->mutex);
        std::optional<PointValue> event;
        {
          // 检查模拟覆盖和更新基线共用管理器锁，防止真实上报与模拟切换交错。
          std::lock_guard lock(mu_);
          const auto current = linksByName_.find(connName);
          if (current == linksByName_.end() || current->second.transport.get() != transport ||
              current->second.singleReports != reports || current->second.simulationValues.contains(update.dst_tag())) {
            continue;
          }
          event = reportSinglePointLocked(current->second, it->second, pv, update.quality(), wireQuality, false);
        }
        if (event) {
          storeAndSendSoe(connName, *event, *reports, replayGeneration);
        }
      }
    }

    auto finishStatus = reader->Finish();
    if (!finishStatus.ok() && !st.stop_requested()) {
      LOG_WARNING("IEC104 DataCenter 订阅异常结束: conn_name={}, conn_id={}, 错误={}",
                  connName,
                  connId,
                  finishStatus.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end() && it->second.dcSubscribeContext == ctx) {
        it->second.lastError = finishStatus.error_message();
      }
    }
  });
}

bool LinkManager::isSimulationValueActive(const std::string& connName, const std::string& tag) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  return it != linksByName_.end() && it->second.simulationValues.contains(tag);
}

std::optional<detail::LastReportedSinglePoint> LinkManager::lastReportedSinglePoint(
    const std::string& connName,
    const std::string& tag) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return std::nullopt;
  }
  auto stateIt = it->second.lastReportedSingleByTag.find(tag);
  if (stateIt == it->second.lastReportedSingleByTag.end()) {
    return std::nullopt;
  }
  return stateIt->second;
}

void LinkManager::rememberReportedSinglePoint(const std::string& connName,
                                              const std::string& tag,
                                              bool value,
                                              DataCenterProto::Quality quality,
                                              std::optional<uint8_t> wireQuality,
                                              const TcpLink* transport) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end() || (transport != nullptr && it->second.transport.get() != transport)) {
    return;
  }
  it->second.lastReportedSingleByTag[tag] = detail::LastReportedSinglePoint{
      .value = value,
      .quality = quality,
      .wireQuality = wireQuality,
  };
}

void LinkManager::detachTimeSyncSubscribeLocked(LinkRuntime* link, SubscribeShutdown* out) {
  if (link == nullptr || out == nullptr) {
    return;
  }
  if (link->dcTimeSyncThread.joinable() || link->dcTimeSyncContext) {
    LOG_INFO("IEC104 摘出对时订阅，待锁外停止: conn_name={}", link->config.conn_name());
  }
  out->connName = link->config.conn_name();
  out->kind = "对时订阅";
  out->thread = std::move(link->dcTimeSyncThread);
  out->context = std::move(link->dcTimeSyncContext);
}

void LinkManager::startTimeSyncSubscribeLocked(const std::string& connName, LinkRuntime* link) {
  if (link == nullptr || !isMasterStation(link->config) || !link->transport) {
    return;
  }
  // 上一轮订阅线程已由 StartLink 在锁内摘出、锁外停止，这里直接启动新的订阅。

  const auto timeSyncTag = normalizeTimeSyncTag(link->config);
  if (timeSyncTag.empty()) {
    LOG_WARNING("IEC104 对时订阅缺少 tag: conn_name={}", connName);
    return;
  }

  std::vector<std::string> tags{timeSyncTag};
  auto* transport = link->transport.get();
  auto connId = link->connId;

  LOG_INFO("IEC104 启动对时订阅: conn_name={}, conn_id={}, tag={}", connName, connId, timeSyncTag);

  link->dcTimeSyncContext = std::make_shared<grpc::ClientContext>();
  auto ctx = link->dcTimeSyncContext;

  link->dcTimeSyncThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [this, connName, ctx, connId, tags, transport](std::stop_token st) {
    std::stop_callback cb(st, [&ctx]() { ctx->TryCancel(); });
    if (st.stop_requested()) {
      return;
    }

    auto reader = dataCenter_.Subscribe(ctx.get(), connId, tags, false);
    if (!reader) {
      LOG_ERROR("IEC104 创建对时订阅失败: conn_name={}, conn_id={}", connName, connId);
      return;
    }

    DataCenterProto::PointUpdate update;
    while (!st.stop_requested() && reader->Read(&update)) {
      int64_t tsMs = update.ts_ms();
      if (tsMs <= 0) {
        switch (update.value().kind_case()) {
        case DataCenterProto::PointValue::kIntValue:
          tsMs = update.value().int_value();
          break;
        case DataCenterProto::PointValue::kDoubleValue:
          tsMs = static_cast<int64_t>(update.value().double_value());
          break;
        case DataCenterProto::PointValue::kDecimalValue: {
          auto decimal = mskdsp::numeric::Decimal20::Parse(
              update.value().decimal_value());
          if (decimal) {
            auto integer = decimal->ToInteger<int64_t>(
                mskdsp::numeric::RoundingMode::kTowardZero);
            if (integer) {
              tsMs = *integer;
            }
          }
          break;
        }
        default:
          break;
        }
      }
      if (tsMs <= 0) {
        auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
        tsMs = now.time_since_epoch().count();
      }
      LOG_INFO("IEC104 对时触发: conn_name={}, ts_ms={}", connName, tsMs);
      transport->SendTimeSync(tsMs);
    }

    auto finishStatus = reader->Finish();
    if (!finishStatus.ok() && !st.stop_requested()) {
      LOG_WARNING("IEC104 对时订阅异常结束: conn_name={}, conn_id={}, 错误={}",
                  connName,
                  connId,
                  finishStatus.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end() && it->second.dcTimeSyncContext == ctx) {
        it->second.lastError = finishStatus.error_message();
      }
    }
  });
}

void LinkManager::detachCommandSubscribeLocked(LinkRuntime* link, SubscribeShutdown* out) {
  if (link == nullptr || out == nullptr) {
    return;
  }
  if (link->dcCommandThread.joinable() || link->dcCommandContext) {
    LOG_INFO("IEC104 摘出命令订阅，待锁外停止: conn_name={}", link->config.conn_name());
  }
  out->connName = link->config.conn_name();
  out->kind = "命令订阅";
  out->thread = std::move(link->dcCommandThread);
  out->context = std::move(link->dcCommandContext);
}

void LinkManager::startCommandSubscribeLocked(const std::string& connName, LinkRuntime* link) {
  if (link == nullptr || !isMasterStation(link->config) || !link->transport) {
    return;
  }
  // 上一轮订阅线程已由 StartLink 在锁内摘出、锁外停止，这里直接启动新的订阅。

  struct PointMeta {
    uint32_t ioa = 0;
    IEC104Proto::PointType type = IEC104Proto::POINT_TYPE_UNSPECIFIED;
    IEC104Proto::PointBusinessType businessType = IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
    IEC104Proto::RemoteControlType remoteControlType = IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE;
    IEC104Proto::CommandExecutionMode commandExecutionMode =
        IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
    mskdsp::numeric::Decimal20 scale =
        mskdsp::numeric::Decimal20::FromInt64(1).value();
    mskdsp::numeric::Decimal20 offset;
  };
  std::vector<std::string> tags;
  std::unordered_map<std::string, PointMeta> metaByTag;
  const auto pointTags = link->pointTable.Tags();
  metaByTag.reserve(pointTags.size());
  tags.reserve(pointTags.size());
  for (const auto& tag : pointTags) {
    auto p = link->pointTable.FindByTag(tag);
    if (!p || (p->businessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL
               && p->businessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST)) {
      continue;
    }
    tags.emplace_back(tag);
    metaByTag.emplace(tag, PointMeta{p->ioa,
                                     p->type,
                                     p->businessType,
                                     p->remoteControlType,
                                     p->commandExecutionMode,
                                     p->scale,
                                     p->offset});
  }
  if (tags.empty()) {
    LOG_INFO("IEC104 命令订阅无遥控或遥调点: conn_name={}", connName);
    return;
  }

  auto* transport = link->transport.get();
  auto connId = link->connId;

  LOG_INFO("IEC104 启动命令订阅: conn_name={}, conn_id={}, tags={}", connName, connId, tags.size());

  link->dcCommandContext = std::make_shared<grpc::ClientContext>();
  auto ctx = link->dcCommandContext;

  link->dcCommandThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [this, connName, ctx, connId, tags, metaByTag, transport](std::stop_token st) {
    std::stop_callback cb(st, [&ctx]() { ctx->TryCancel(); });
    if (st.stop_requested()) {
      return;
    }

    auto reader = dataCenter_.Subscribe(ctx.get(), connId, tags, false);
    if (!reader) {
      LOG_ERROR("IEC104 创建命令订阅失败: conn_name={}, conn_id={}, tags={}", connName, connId, tags.size());
      return;
    }

    DataCenterProto::PointUpdate update;
    while (!st.stop_requested() && reader->Read(&update)) {
      if (update.src_conn_id() == connId) {
        continue;
      }
      auto it = metaByTag.find(update.dst_tag());
      if (it == metaByTag.end()) {
        continue;
      }
      if (it->second.businessType == IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST) {
        if (it->second.type != IEC104Proto::POINT_TYPE_FLOAT) {
          LOG_WARNING("IEC104 遥调点协议类型不是浮点: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        mskdsp::numeric::Decimal20 value;
        if (!pointValueToDecimal(update.value(), &value)) {
          LOG_DEBUG("IEC104 设点点值类型不匹配: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        double rawValue = 0;
        if (!reverseScale(value, it->second.scale, it->second.offset, &rawValue)) {
          LOG_WARNING("IEC104 设点反向缩放失败: conn_name={}, tag={}, value={}",
                      connName, update.dst_tag(), value.ToString());
          continue;
        }
        LOG_INFO("IEC104 触发设点命令: conn_name={}, tag={}, ioa={}, value={}",
                 connName, update.dst_tag(), it->second.ioa, value.ToString());
        transport->SendSetpointCommand(it->second.ioa, rawValue);
      } else if (it->second.businessType == IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL) {
        if (it->second.type != IEC104Proto::POINT_TYPE_SINGLE) {
          LOG_WARNING("IEC104 遥控点协议类型不是单点: conn_name={}, tag={}", connName, update.dst_tag());
          continue;
        }
        uint8_t value = 0;
        if (it->second.remoteControlType == IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE) {
          if (!pointValueToDoubleControl(update.value(), &value)) {
            LOG_WARNING("IEC104 双点遥控值非法，要求 int64 1/2 或 BOOL: conn_name={}, tag={}",
                        connName, update.dst_tag());
            continue;
          }
        } else {
          bool boolValue = false;
          if (!pointValueToBool(update.value(), &boolValue)) {
            LOG_DEBUG("IEC104 单点遥控值类型不匹配: conn_name={}, tag={}", connName, update.dst_tag());
            continue;
          }
          value = boolValue ? 1 : 0;
        }
        LOG_INFO("IEC104 触发遥控命令: conn_name={}, tag={}, ioa={}, type={}, value={}, mode={}",
                 connName, update.dst_tag(), it->second.ioa,
                 static_cast<int>(it->second.remoteControlType), value,
                 static_cast<int>(it->second.commandExecutionMode));
        transport->SendRemoteControl(it->second.ioa,
                                     it->second.remoteControlType,
                                     value,
                                     it->second.commandExecutionMode);
      }
    }

    auto finishStatus = reader->Finish();
    if (!finishStatus.ok() && !st.stop_requested()) {
      LOG_WARNING("IEC104 命令订阅异常结束: conn_name={}, conn_id={}, 错误={}",
                  connName,
                  connId,
                  finishStatus.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end() && it->second.dcCommandContext == ctx) {
        it->second.lastError = finishStatus.error_message();
      }
    }
  });
}

grpc::Status LinkManager::handleClientPointValue(const std::string& connName, const PointValue& pv) {
  uint32_t connId = 0;
  std::string tag;
  IEC104Proto::PointType type = IEC104Proto::POINT_TYPE_UNSPECIFIED;
  mskdsp::numeric::Decimal20 scale =
      mskdsp::numeric::Decimal20::FromInt64(1).value();
  mskdsp::numeric::Decimal20 offset;
  mskdsp::numeric::Decimal20 deadband;
  std::optional<mskdsp::numeric::Decimal20> last;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    connId = it->second.connId;
    auto p = it->second.pointTable.FindByIoa(pv.ioa);
    if (!p) {
      return grpc::Status::OK;
    }
    tag = p->tag;
    type = p->type;
    scale = p->scale;
    offset = p->offset;
    deadband = p->deadband;
    auto lastIt = it->second.lastReportedByTag.find(tag);
    if (lastIt != it->second.lastReportedByTag.end()) {
      last = lastIt->second;
    }
  }

  if (pv.type != IEC104Proto::POINT_TYPE_UNSPECIFIED && pv.type != type) {
    LOG_WARNING("IEC104 点类型不一致: conn_name={}, tag={}, 配置类型={}, 实际类型={}",
                connName,
                tag,
                static_cast<int>(type),
                static_cast<int>(pv.type));
    return grpc::Status::OK;
  }

  if (type == IEC104Proto::POINT_TYPE_FLOAT) {
    auto quality = toDataCenterQuality(pv.quality);
    mskdsp::numeric::Decimal20 engValue;
    if (!applyScale(pv.doubleValue, scale, offset, &engValue)) {
      LOG_WARNING("IEC104 工程量换算失败: conn_name={}, tag={}, raw={}, scale={}, offset={}",
                  connName, tag, pv.doubleValue, scale.ToString(), offset.ToString());
      return grpc::Status(grpc::StatusCode::OUT_OF_RANGE,
                          "IEC104 工程量换算结果超出 Decimal20 范围");
    }
    if (!shouldReport(engValue, deadband, last)) {
      LOG_DEBUG("IEC104 死区过滤上报: conn_name={}, tag={}, value={}, last={}, 死区={}",
                connName,
                tag,
                engValue.ToString(),
                last->ToString(),
                deadband.ToString());
      return grpc::Status::OK;
    }
    auto st = dataCenter_.PublishDecimal(
        connId, tag, engValue.ToFixedString(), quality, pv.tsMs);
    if (!st.ok()) {
      LOG_WARNING("IEC104 发布点位失败: conn_name={}, tag={}, 错误={}", connName, tag, st.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.lastError = st.error_message();
      }
    } else {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.lastReportedByTag[tag] = engValue;
      }
    }
    return st;
  }
  if (type == IEC104Proto::POINT_TYPE_SINGLE) {
    DataCenterProto::Quality quality = DataCenterProto::QUALITY_GOOD;
    if ((pv.quality & kIec104QualityInvalid) != 0) {
      quality = DataCenterProto::QUALITY_BAD;
    }
    auto st = dataCenter_.PublishBool(connId, tag, pv.boolValue, quality, pv.tsMs);
    if (!st.ok()) {
      LOG_WARNING("IEC104 发布点位失败: conn_name={}, tag={}, 错误={}", connName, tag, st.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.lastError = st.error_message();
      }
    }
    return st;
  }

  LOG_WARNING("IEC104 点类型不匹配: conn_name={}, tag={}, type={}", connName, tag, static_cast<int>(type));
  return grpc::Status::OK;
}

CommandResult LinkManager::handleCommandValue(const std::string& connName, const CommandValue& cv) {
  uint32_t connId = 0;
  std::string tag;
  IEC104Proto::PointType type = IEC104Proto::POINT_TYPE_UNSPECIFIED;
  IEC104Proto::PointBusinessType businessType = IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
  IEC104Proto::RemoteControlType remoteControlType = IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE;
  mskdsp::numeric::Decimal20 scale =
      mskdsp::numeric::Decimal20::FromInt64(1).value();
  mskdsp::numeric::Decimal20 offset;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return rejectCommand(std::format("未找到链路: {}", connName));
    }
    if (!isSlaveStation(it->second.config)) {
      LOG_INFO("IEC104 非从站收到命令，忽略发布: conn_name={}", connName);
      return CommandResult{};
    }
    connId = it->second.connId;
    auto p = it->second.pointTable.FindByIoa(cv.ioa);
    if (!p) {
      return rejectCommand(std::format("点表未找到 IOA: {}", cv.ioa));
    }
    tag = p->tag;
    type = p->type;
    businessType = p->businessType;
    remoteControlType = p->remoteControlType;
    scale = p->scale;
    offset = p->offset;
  }

  if (cv.type != IEC104Proto::POINT_TYPE_UNSPECIFIED && cv.type != type) {
    LOG_WARNING("IEC104 命令点类型不一致: conn_name={}, tag={}, 配置类型={}, 实际类型={}",
                connName,
                tag,
                static_cast<int>(type),
                static_cast<int>(cv.type));
    return rejectCommand("IEC104 命令点类型不一致");
  }

  DataCenterProto::ExecuteCommandRequest req;
  req.mutable_src()->set_conn_id(connId);
  req.mutable_src()->set_tag(tag);
  req.set_quality(DataCenterProto::QUALITY_GOOD);
  req.set_timeout_ms(kSynchronousCommandTimeoutMs);
  req.set_request_id(std::format("IEC104:{}:{}", connName, cv.ioa));

  if (type == IEC104Proto::POINT_TYPE_FLOAT) {
    if (businessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST) {
      LOG_WARNING("IEC104 设点命令目标不是遥调点: conn_name={}, tag={}, business_type={}",
                  connName, tag, static_cast<int>(businessType));
      return rejectCommand("IEC104 设点命令目标不是遥调点");
    }
    mskdsp::numeric::Decimal20 engValue;
    if (!applyScale(cv.doubleValue, scale, offset, &engValue)) {
      LOG_WARNING("IEC104 设点工程量换算失败: conn_name={}, tag={}, raw={}, scale={}, offset={}",
                  connName, tag, cv.doubleValue, scale.ToString(), offset.ToString());
      return rejectCommand("IEC104 设点工程量换算失败");
    }
    req.mutable_value()->set_decimal_value(engValue.ToFixedString());
    DataCenterProto::ExecuteCommandResponse resp;
    auto st = dataCenter_.ExecuteCommand(req, &resp);
    if (!st.ok()) {
      LOG_WARNING("IEC104 同步执行设点失败: conn_name={}, tag={}, 错误={}", connName, tag, st.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.lastError = st.error_message();
      }
      return rejectCommand(st.error_message());
    }
    if (resp.status() != DataCenterProto::COMMAND_ACCEPTED) {
      auto reason = resp.reason().empty() ? commandStatusToString(resp.status()) : resp.reason();
      LOG_WARNING("IEC104 设点被同步命令链路拒绝: conn_name={}, tag={}, value={}, status={}, reject_code={}, 原因={}",
                  connName,
                  tag,
                  engValue.ToString(),
                  static_cast<int>(resp.status()),
                  static_cast<int>(resp.reject_code()),
                  reason);
      return rejectCommand(reason);
    }
    LOG_INFO("IEC104 设点同步执行成功: conn_name={}, tag={}, value={}",
             connName, tag, engValue.ToString());
    return CommandResult{};
  }

  if (type == IEC104Proto::POINT_TYPE_SINGLE) {
    if (businessType != IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL) {
      LOG_WARNING("IEC104 遥控命令目标不是遥控点: conn_name={}, tag={}, business_type={}",
                  connName, tag, static_cast<int>(businessType));
      return rejectCommand("IEC104 遥控命令目标不是遥控点");
    }
    if (cv.remoteControlType != remoteControlType) {
      LOG_WARNING("IEC104 遥控命令类型不一致: conn_name={}, tag={}, 配置类型={}, 实际类型={}",
                  connName, tag, static_cast<int>(remoteControlType), static_cast<int>(cv.remoteControlType));
      return rejectCommand("IEC104 遥控命令类型不一致");
    }
    if (remoteControlType == IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE) {
      if (cv.controlValue != 1 && cv.controlValue != 2) {
        LOG_WARNING("IEC104 双点遥控状态非法: conn_name={}, tag={}, value={}",
                    connName, tag, cv.controlValue);
        return rejectCommand("IEC104 双点遥控状态非法");
      }
      req.mutable_value()->set_int_value(cv.controlValue);
    } else {
      req.mutable_value()->set_bool_value(cv.boolValue);
    }
    DataCenterProto::ExecuteCommandResponse resp;
    auto st = dataCenter_.ExecuteCommand(req, &resp);
    if (!st.ok()) {
      LOG_WARNING("IEC104 同步执行遥控失败: conn_name={}, tag={}, 错误={}", connName, tag, st.error_message());
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.lastError = st.error_message();
      }
      return rejectCommand(st.error_message());
    }
    if (resp.status() != DataCenterProto::COMMAND_ACCEPTED) {
      auto reason = resp.reason().empty() ? commandStatusToString(resp.status()) : resp.reason();
      LOG_WARNING("IEC104 遥控被同步命令链路拒绝: conn_name={}, tag={}, value={}, status={}, reject_code={}, 原因={}",
                  connName,
                  tag,
                  remoteControlType == IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE
                      ? static_cast<int>(cv.controlValue)
                      : static_cast<int>(cv.boolValue),
                  static_cast<int>(resp.status()),
                  static_cast<int>(resp.reject_code()),
                  reason);
      return rejectCommand(reason);
    }
    LOG_INFO("IEC104 遥控同步执行成功: conn_name={}, tag={}, type={}, value={}",
             connName, tag, static_cast<int>(remoteControlType),
             remoteControlType == IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE
                 ? static_cast<int>(cv.controlValue)
                 : static_cast<int>(cv.boolValue));
    return CommandResult{};
  }

  LOG_WARNING("IEC104 命令点类型不匹配: conn_name={}, tag={}, type={}", connName, tag, static_cast<int>(type));
  return rejectCommand("IEC104 点类型不支持命令执行");
}

grpc::Status LinkManager::setSystemClock(int64_t tsMs) {
  timespec requested{};
  requested.tv_sec = static_cast<time_t>(tsMs / 1000);
  requested.tv_nsec = static_cast<long>((tsMs % 1000) * 1'000'000);
  if (::clock_settime(CLOCK_REALTIME, &requested) == 0) {
    return grpc::Status::OK;
  }

  const auto error = errno;
  return grpc::Status(grpc::StatusCode::PERMISSION_DENIED,
                      std::format("errno={}: {}", error, std::strerror(error)));
}

grpc::Status LinkManager::handleTimeSyncCommand(const std::string& connName, int64_t tsMs) {
  if (tsMs <= 0) {
    LOG_WARNING("IEC104 对时时间戳无效: conn_name={}", connName);
    return grpc::Status::OK;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    if (!isSlaveStation(it->second.config)) {
      LOG_INFO("IEC104 非从站收到对时命令，忽略设置系统时间: conn_name={}", connName);
      return grpc::Status::OK;
    }
  }

  auto status = systemTimeSetter_(tsMs);
  if (!status.ok()) {
    LOG_ERROR("IEC104 设置系统时间失败: conn_name={}, ts_ms={}, 原因={}",
              connName, tsMs, status.error_message());
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it != linksByName_.end()) {
      it->second.lastError = status.error_message();
    }
    return status;
  }

  LOG_INFO("IEC104 已设置系统时间: conn_name={}, ts_ms={}", connName, tsMs);
  return grpc::Status::OK;
}

std::vector<PointValue> LinkManager::buildInterrogationSnapshot(
    const std::string& connName, const std::vector<std::string>& requestedTags) {
  uint32_t connId = 0;
  std::unordered_map<std::string, PointTable::Point> metaByTag;
  std::unordered_map<std::string, IEC104Proto::SimulationPoint> simulationValues;
  std::vector<std::string> tags;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return {};
    }
    connId = it->second.connId;
    tags = requestedTags.empty() ? it->second.pointTable.Tags() : requestedTags;
    metaByTag.reserve(tags.size());
    for (const auto& tag : tags) {
      auto p = it->second.pointTable.FindByTag(tag);
      if (p) {
        metaByTag.emplace(tag, *p);
      }
    }
    simulationValues = it->second.simulationValues;
  }

  DataCenterProto::GetLatestResponse resp;
  std::vector<std::string> realTags;
  for (const auto& tag : tags) {
    const auto it = metaByTag.find(tag);
    if (it != metaByTag.end() && !it->second.fixedValueEnabled && !simulationValues.contains(tag)) {
      realTags.push_back(tag);
    }
  }
  // 全固定/模拟快照完全独立于 DataCenter；含真实点的总召与恢复查询最多等待一秒。
  auto status = realTags.empty() ? grpc::Status::OK : dataCenter_.GetLatest(connId, realTags, &resp, 1000);
  if (!status.ok()) {
    LOG_WARNING("IEC104 查询快照失败: conn_name={}, 错误={}", connName, status.error_message());
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it != linksByName_.end()) {
      it->second.lastError = status.error_message();
    }
    resp.Clear();
  }

  std::unordered_map<std::string, PointValue> valuesByTag;
  valuesByTag.reserve(static_cast<size_t>(resp.updates_size()) + simulationValues.size());
  for (const auto& update : resp.updates()) {
    auto it = metaByTag.find(update.dst_tag());
    if (it == metaByTag.end()) {
      continue;
    }
    if (it->second.type == IEC104Proto::POINT_TYPE_FLOAT) {
      mskdsp::numeric::Decimal20 value;
      if (!pointValueToDecimal(update.value(), &value)) {
        continue;
      }
      double rawValue = 0;
      if (!reverseScale(value, it->second.scale, it->second.offset, &rawValue)) {
        LOG_WARNING("IEC104 总召点值反向缩放失败: conn_name={}, tag={}, value={}",
                    connName, update.dst_tag(), value.ToString());
        continue;
      }
      PointValue mv;
      mv.ioa = it->second.ioa;
      mv.type = IEC104Proto::POINT_TYPE_FLOAT;
      mv.doubleValue = rawValue;
      mv.quality = detail::WireQuality(
          update.quality(), detail::ExplicitWireQuality(update, detail::kMeasuredValueQualityMask));
      mv.tsMs = update.ts_ms();
      valuesByTag[update.dst_tag()] = std::move(mv);
    } else if (it->second.type == IEC104Proto::POINT_TYPE_SINGLE) {
      bool value = false;
      if (!pointValueToBool(update.value(), &value)) {
        continue;
      }
      PointValue pv;
      pv.ioa = it->second.ioa;
      pv.type = IEC104Proto::POINT_TYPE_SINGLE;
      pv.boolValue = value;
      pv.quality = detail::WireQuality(
          update.quality(), detail::ExplicitWireQuality(update, detail::kSinglePointQualityMask));
      pv.tsMs = update.ts_ms();
      valuesByTag[update.dst_tag()] = std::move(pv);
    }
  }

  for (const auto& tag : tags) {
    auto simIt = simulationValues.find(tag);
    auto metaIt = metaByTag.find(tag);
    if (metaIt != metaByTag.end()) {
      if (auto fixed = detail::MakeFixedPointValue(metaIt->second, currentTimestampMs())) {
        valuesByTag[tag] = *fixed;
        continue;
      }
    }
    if (simIt == simulationValues.end() || metaIt == metaByTag.end()) {
      continue;
    }
    const auto& sim = simIt->second;
    PointValue pv;
    pv.ioa = metaIt->second.ioa;
    pv.type = metaIt->second.type;
    pv.quality = static_cast<uint8_t>(sim.quality());
    pv.tsMs = sim.ts_ms();
    if (metaIt->second.type == IEC104Proto::POINT_TYPE_FLOAT && sim.has_double_value()) {
      if (!isValidSimulationFloat(sim.double_value())) {
        LOG_WARNING("IEC104 总召跳过超出短浮点范围的模拟值: conn_name={}, tag={}", connName, tag);
        continue;
      }
      pv.doubleValue = sim.double_value();
    } else if (metaIt->second.type == IEC104Proto::POINT_TYPE_SINGLE && sim.has_bool_value()) {
      pv.boolValue = sim.bool_value();
    } else {
      continue;
    }
    valuesByTag[tag] = std::move(pv);
  }

  std::vector<PointValue> out;
  out.reserve(valuesByTag.size());
  for (const auto& tag : tags) {
    auto it = valuesByTag.find(tag);
    if (it != valuesByTag.end()) {
      out.emplace_back(it->second);
    }
  }
  return out;
}

std::vector<PointValue> LinkManager::buildActivationSnapshot(const std::string& connName) {
  std::vector<PointValue> snapshot;
  std::vector<std::string> restoreTags;
  std::unordered_map<std::string, std::optional<detail::LastReportedSinglePoint>> initialSingleBaselines;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = linksByName_.find(connName);
    if (it == linksByName_.end() || !isSlaveStation(it->second.config)) {
      return {};
    }
    for (const auto& tag : it->second.pointTable.Tags()) {
      const auto point = it->second.pointTable.FindByTag(tag);
      if (!point) {
        continue;
      }
      if (auto fixed = detail::MakeFixedPointValue(*point, currentTimestampMs())) {
        snapshot.push_back(*fixed);
      } else if (it->second.fixedRefreshTags.contains(tag)) {
        restoreTags.push_back(tag);
        if (point->type == IEC104Proto::POINT_TYPE_SINGLE) {
          const auto baseline = it->second.lastReportedSingleByTag.find(tag);
          initialSingleBaselines[tag] = baseline == it->second.lastReportedSingleByTag.end()
              ? std::nullopt : std::optional(baseline->second);
        }
      }
    }
  }
  if (!restoreTags.empty()) {
    auto restored = buildInterrogationSnapshot(connName, restoreTags);
    snapshot.insert(snapshot.end(), restored.begin(), restored.end());
  }
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return {};
  }
  // 查询期间订阅可能已取得更新的真实遥信；保留该基线与已排队的新 SOE，不倒退到旧快照。
  std::erase_if(snapshot, [&link = it->second, &initialSingleBaselines](const PointValue& value) {
    const auto point = link.pointTable.FindByIoa(value.ioa);
    if (!point || point->fixedValueEnabled || value.type != IEC104Proto::POINT_TYPE_SINGLE) {
      return false;
    }
    const auto initial = initialSingleBaselines.find(point->tag);
    const auto current = link.lastReportedSingleByTag.find(point->tag);
    if (initial == initialSingleBaselines.end()) {
      return true;
    }
    if (current == link.lastReportedSingleByTag.end()) {
      return initial->second.has_value();
    }
    return !initial->second || current->second.value != initial->second->value ||
        current->second.quality != initial->second->quality ||
        current->second.wireQuality != initial->second->wireQuality;
  });
  for (const auto& value : snapshot) {
    const auto point = it->second.pointTable.FindByIoa(value.ioa);
    if (!point) {
      continue;
    }
    if (value.type == IEC104Proto::POINT_TYPE_SINGLE) {
      it->second.lastReportedSingleByTag[point->tag] =
          detail::LastReportedSinglePoint{value.boolValue, toDataCenterQuality(value.quality), value.quality};
    }
    // 解除固定的恢复点持续保留到下一次点表更新，重连时再次恢复最新真实值。
    LOG_INFO("IEC104 从站激活快照已准备: conn_name={}, tag={}, ioa={}, 固定值模式={}",
             connName, point->tag, value.ioa, point->fixedValueEnabled);
  }
  return snapshot;
}

grpc::Status LinkManager::fillSimulationSnapshotLocked(
    const LinkRuntime& link, IEC104Proto::SimulationSnapshot* out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  out->Clear();
  out->set_conn_name(link.config.conn_name());
  // 整体读取仍按 IOA 升序。只对已模拟的点各查一次地址，不为每次比较复制工程量配置。
  std::vector<std::pair<uint32_t, const IEC104Proto::SimulationPoint*>> values;
  values.reserve(link.simulationValues.size());
  for (const auto& [tag, value] : link.simulationValues) {
    const auto point = link.pointTable.FindByTag(tag);
    if (point) values.emplace_back(point->ioa, &value);
  }
  std::sort(values.begin(), values.end(), [](const auto& left, const auto& right) {
    if (left.first == right.first) return left.second->tag() < right.second->tag();
    return left.first < right.first;
  });
  for (const auto& entry : values) *out->add_points() = *entry.second;
  out->set_total(out->points_size());
  return grpc::Status::OK;
}

grpc::Status LinkManager::GenerateSimulationValues(
    const IEC104Proto::SimulationRequest& request, IEC104Proto::SimulationSnapshot* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  const auto& connName = request.conn_name();
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }
  const bool incremental = request.mode() == IEC104Proto::SIMULATION_MODE_INCREMENT;
  const auto boolMode = request.bool_mode();
  constexpr double kIncrementStartValue = 1.0;
  constexpr double kIncrementStep = 1.0;

  struct SimulationPointMeta {
    std::string tag;
    PointTable::Point point;
  };
  std::vector<SimulationPointMeta> pointMetas;
  std::unordered_map<std::string, IEC104Proto::SimulationPoint> previousValues;
  uint32_t connId = 0;
  size_t configuredPointCount = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    if (!isSlaveStation(it->second.config)) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "仅允许 IEC104 从站生成模拟值");
    }
    if (it->second.pointTable.Tags().empty()) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表未配置，无法生成模拟值");
    }

    connId = it->second.connId;
    previousValues = it->second.simulationValues;
    const auto pointTags = it->second.pointTable.Tags();
    configuredPointCount = pointTags.size();
    pointMetas.reserve(configuredPointCount);
    for (const auto& tag : pointTags) {
      auto point = it->second.pointTable.FindByTag(tag);
      if (point && !point->fixedValueEnabled && PointTable::IsSimulationBusinessType(point->businessType)) {
        pointMetas.push_back(SimulationPointMeta{tag, std::move(*point)});
      }
    }
    if (pointMetas.empty()) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表中没有可模拟的遥信或遥测点");
    }
  }

  std::unordered_map<std::string, bool> currentBoolValues;
  if (boolMode == IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT) {
    std::vector<std::string> missingTags;
    for (const auto& meta : pointMetas) {
      if (meta.point.type != IEC104Proto::POINT_TYPE_SINGLE) {
        continue;
      }
      auto previousIt = previousValues.find(meta.tag);
      if (previousIt != previousValues.end() && previousIt->second.has_bool_value()) {
        currentBoolValues.emplace(meta.tag, previousIt->second.bool_value());
      } else {
        missingTags.push_back(meta.tag);
      }
    }

    if (!missingTags.empty()) {
      if (connId == 0) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "没有可取反的当前遥信值");
      }
      DataCenterProto::GetLatestResponse latest;
      status = dataCenter_.GetLatest(connId, missingTags, &latest);
      if (!status.ok()) {
        LOG_WARNING("IEC104 读取当前遥信值失败: conn_name={}, 错误={}", connName, status.error_message());
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            std::format("无法读取当前遥信值: {}", status.error_message()));
      }
      for (const auto& update : latest.updates()) {
        bool value = false;
        if (pointValueToBool(update.value(), &value)) {
          currentBoolValues[update.dst_tag()] = value;
        }
      }
    }

    for (const auto& tag : missingTags) {
      if (!currentBoolValues.contains(tag)) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            std::format("遥信 {} 没有可取反的当前值", tag));
      }
    }
  }

  std::mt19937_64 rng(std::random_device{}());
  std::uniform_real_distribution<double> floatDistribution(0.0, 100.0);
  std::bernoulli_distribution boolDistribution(0.5);
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  if (incremental) {
    std::stable_sort(pointMetas.begin(), pointMetas.end(), [](const auto& lhs, const auto& rhs) {
      return lhs.point.ioa < rhs.point.ioa;
    });
  }

  std::unordered_map<std::string, IEC104Proto::SimulationPoint> generatedValues;
  generatedValues.reserve(pointMetas.size());
  size_t floatIndex = 0;
  for (const auto& meta : pointMetas) {
    const auto& tag = meta.tag;
    const auto& point = meta.point;
    IEC104Proto::SimulationPoint sim;
    sim.set_tag(tag);
    sim.set_type(point.type);
    sim.set_quality(0);
    sim.set_ts_ms(now);
    if (point.type == IEC104Proto::POINT_TYPE_FLOAT) {
      if (incremental) {
        sim.set_double_value(kIncrementStartValue + static_cast<double>(floatIndex) * kIncrementStep);
      } else {
        sim.set_double_value(floatDistribution(rng));
      }
      ++floatIndex;
    } else if (point.type == IEC104Proto::POINT_TYPE_SINGLE) {
      bool value = false;
      switch (boolMode) {
      case IEC104Proto::SIMULATION_BOOL_MODE_ALL_FALSE:
        value = false;
        break;
      case IEC104Proto::SIMULATION_BOOL_MODE_ALL_TRUE:
        value = true;
        break;
      case IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT:
        value = !currentBoolValues.at(tag);
        break;
      case IEC104Proto::SIMULATION_BOOL_MODE_RANDOM:
      default:
        value = boolDistribution(rng);
        break;
      }
      sim.set_bool_value(value);
    } else {
      continue;
    }
    generatedValues.emplace(tag, std::move(sim));
  }
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  if (!isSlaveStation(it->second.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "仅允许 IEC104 从站生成模拟值");
  }
  size_t currentSimulationPointCount = 0;
  for (const auto& tag : it->second.pointTable.Tags()) {
    const auto currentPoint = it->second.pointTable.FindByTag(tag);
    if (currentPoint && !currentPoint->fixedValueEnabled && PointTable::IsSimulationBusinessType(currentPoint->businessType)) {
      ++currentSimulationPointCount;
    }
  }
  if (currentSimulationPointCount != pointMetas.size()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表在生成期间发生变化，请重试");
  }
  for (const auto& meta : pointMetas) {
    const auto currentPoint = it->second.pointTable.FindByTag(meta.tag);
    if (!currentPoint || currentPoint->ioa != meta.point.ioa || currentPoint->type != meta.point.type
        || currentPoint->businessType != meta.point.businessType || currentPoint->fixedValueEnabled) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表在生成期间发生变化，请重试");
    }
  }
  it->second.simulationValues = std::move(generatedValues);
  // 先写入快照，再由订阅线程按 Tag 屏蔽对应真实值，避免模拟快照尚未就绪。
  const char* boolModeLabel = "随机";
  switch (boolMode) {
  case IEC104Proto::SIMULATION_BOOL_MODE_ALL_FALSE:
    boolModeLabel = "全假";
    break;
  case IEC104Proto::SIMULATION_BOOL_MODE_ALL_TRUE:
    boolModeLabel = "全真";
    break;
  case IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT:
    boolModeLabel = "取反";
    break;
  case IEC104Proto::SIMULATION_BOOL_MODE_RANDOM:
  default:
    break;
  }
  LOG_INFO("IEC104 已生成固定模拟值: conn_name={}, 遥测模式={}, 遥信模式={}, 遥测点数={}, 总点数={}, 已排除非模拟业务点数={}",
           connName, incremental ? "递增" : "随机", boolModeLabel, floatIndex, it->second.simulationValues.size(),
           configuredPointCount - it->second.simulationValues.size());
  return fillSimulationSnapshotLocked(it->second, out);
}

grpc::Status LinkManager::SetSimulationValues(
    const IEC104Proto::SetSimulationValuesRequest& request, IEC104Proto::SimulationSnapshot* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  const auto& connName = request.conn_name();
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }
  if (request.points().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请选择至少一个模拟点，清除全部模拟请使用清除接口");
  }

  // 校验和替换共用链路锁，避免并发点表更新或固定上报配置变更使已校验数据失效。
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  auto& link = it->second;
  if (!isSlaveStation(link.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "仅允许 IEC104 从站设置模拟值");
  }
  if (link.pointTable.Tags().empty()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "点表未配置，无法设置模拟值");
  }

  const auto now = currentTimestampMs();
  std::unordered_map<std::string, IEC104Proto::SimulationPoint> values;
  values.reserve(request.points_size());
  for (const auto& requested : request.points()) {
    const auto& tag = requested.tag();
    const auto point = link.pointTable.FindByTag(tag);
    if (!point) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("模拟点不存在: {}", tag));
    }
    if (values.contains(tag)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("模拟点重复: {}", tag));
    }
    if (requested.type() != point->type) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("模拟点类型与点表不一致: {}", tag));
    }
    if (point->fixedValueEnabled) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("已启用固定上报值的点不能设置临时模拟: {}", tag));
    }
    const bool isFloatTelemetry = point->type == IEC104Proto::POINT_TYPE_FLOAT &&
        point->businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY;
    const bool isSingleTeleindication = point->type == IEC104Proto::POINT_TYPE_SINGLE &&
        point->businessType == IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION;
    if (!isFloatTelemetry && !isSingleTeleindication) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("仅浮点遥测和单点遥信支持临时模拟: {}", tag));
    }

    IEC104Proto::SimulationPoint value;
    value.set_tag(tag);
    value.set_type(point->type);
    value.set_quality(kIec104QualityGood);
    value.set_ts_ms(now);
    if (isFloatTelemetry) {
      if (!requested.has_double_value() || requested.has_bool_value()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("遥测模拟点必须仅填写浮点值: {}", tag));
      }
      if (!isValidSimulationFloat(requested.double_value())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("遥测模拟值必须有限且在短浮点范围内: {}", tag));
      }
      // 快照保存要上送的值，编码时直接转为短浮点，不经过倍率与偏移。
      value.set_double_value(requested.double_value());
    } else {
      if (!requested.has_bool_value() || requested.has_double_value()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("遥信模拟点必须仅填写布尔值: {}", tag));
      }
      value.set_bool_value(requested.bool_value());
    }
    values.emplace(tag, std::move(value));
  }

  // 整份请求通过校验才替换；未选点随旧快照移除，立即恢复真实数据路径，不主动发送。
  link.simulationValues = std::move(values);
  LOG_INFO("IEC104 已手动设置临时模拟快照: conn_name={}, 点数={}, 未选点恢复真实数据路径", connName, link.simulationValues.size());
  return fillSimulationSnapshotLocked(link, out);
}

grpc::Status LinkManager::GetSimulationSnapshot(
    const std::string& connName, IEC104Proto::SimulationSnapshot* out,
    const IEC104Proto::SimulationSelection* selection) const {
  if (!out) return {grpc::StatusCode::INVALID_ARGUMENT, "模拟值响应为空"};
  if (selection && (selection->tags_size() > 1000 ||
      std::any_of(selection->tags().begin(), selection->tags().end(), [](const auto& tag) { return tag.empty(); }))) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "模拟值查询最多允许 1000 个非空标签"};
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
  if (!isSlaveStation(it->second.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模拟值仅支持 IEC104 从站链路");
  }
  if (!selection) return fillSimulationSnapshotLocked(it->second, out);
  out->Clear();
  out->set_conn_name(connName);
  const auto& values = it->second.simulationValues;
  out->set_total(values.size());
  std::unordered_set<std::string_view> seen;
  for (const auto& tag : selection->tags()) {
    if (!seen.insert(tag).second) continue;
    const auto value = values.find(tag);
    if (value != values.end()) *out->add_points() = value->second;
  }
  LOG_DEBUG("IEC104 按标签查询模拟值: conn_name={}, 请求数={}, 返回数={}, 总数={}",
            connName, selection->tags_size(), out->points_size(), out->total());
  return grpc::Status::OK;
}

grpc::Status LinkManager::ApplySimulationValues(const std::string& connName) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }
  std::shared_ptr<SinglePointReports> reports;
  {
    std::lock_guard lock(mu_);
    const auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    reports = it->second.singleReports;
  }
  return sendSimulationValues(connName, reports, false);
}

grpc::Status LinkManager::sendSimulationValues(const std::string& connName,
                                                const std::shared_ptr<SinglePointReports>& reports,
                                                bool periodic) {
  std::unique_lock reportLock(reports->mutex, std::defer_lock);
  if (periodic) {
    // 当前连接正在处理变位时保留到期计划，下一轮再试，避免阻塞其他连接的调度。
    if (!reportLock.try_lock()) {
      return grpc::Status::OK;
    }
  } else {
    reportLock.lock();
  }
  std::vector<PointValue> events;
  uint64_t replayGeneration = 0;
  {
    std::lock_guard lock(mu_);
    const auto it = linksByName_.find(connName);
    if (it == linksByName_.end() || it->second.singleReports != reports) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "发送模拟值期间链路已变更");
    }
    auto& link = it->second;
    if (periodic && !link.simulationPeriodic.ConsumeDue(
                        detail::SimulationPeriodicSchedule::Clock::now(), simulationPeriodicReadyLocked(link))) {
      return grpc::Status::OK;
    }
    auto status = sendSimulationValuesLocked(connName, link, periodic, events);
    if (!status.ok()) {
      return status;
    }
    if (periodic) {
      link.simulationPeriodic.MarkSent(currentTimestampMs());
      LOG_INFO("IEC104 模拟周期快照已提交发送: conn_name={}, 时间毫秒={}", connName, link.simulationPeriodic.lastSentMs());
    }
    replayGeneration = link.config.soe_replay_enabled() ? link.soeReplayGeneration : 0;
  }
  // 批量模拟可能同时产生多个事件，逐条写库时不阻塞其他连接的管理操作。
  for (const auto& event : events) {
    storeAndSendSoe(connName, event, *reports, replayGeneration);
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::sendSimulationValuesLocked(const std::string& connName, LinkRuntime& link,
                                                      bool activeOnly, std::vector<PointValue>& events) {
  if (!isSlaveStation(link.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "仅允许 IEC104 从站应用模拟值");
  }
  if (link.simulationValues.empty()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "当前没有模拟值，请先生成");
  }
  if (link.state != IEC104Proto::LINK_STATE_RUNNING || !link.transport) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路未运行");
  }
  std::vector<PointValue> values;
  values.reserve(link.simulationValues.size());
  for (const auto& tag : link.pointTable.Tags()) {
    auto simIt = link.simulationValues.find(tag);
    auto point = link.pointTable.FindByTag(tag);
    if (point && point->fixedValueEnabled) {
      LOG_DEBUG("IEC104 应用模拟值跳过持久化固定点: conn_name={}, tag={}, ioa={}", connName, tag, point->ioa);
      continue;
    }
    if (simIt == link.simulationValues.end() || !point) {
      continue;
    }
    PointValue pv;
    pv.ioa = point->ioa;
    pv.type = point->type;
    pv.quality = static_cast<uint8_t>(simIt->second.quality());
    pv.tsMs = simIt->second.ts_ms();
    if (point->type == IEC104Proto::POINT_TYPE_FLOAT && simIt->second.has_double_value()) {
      if (!isValidSimulationFloat(simIt->second.double_value())) {
        LOG_WARNING("IEC104 模拟遥测超出短浮点范围: conn_name={}, tag={}", connName, tag);
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "模拟浮点值必须有限且在短浮点范围内");
      }
      pv.doubleValue = simIt->second.double_value();
    } else if (point->type == IEC104Proto::POINT_TYPE_SINGLE && simIt->second.has_bool_value()) {
      pv.boolValue = simIt->second.bool_value();
    } else {
      continue;
    }
    values.push_back(pv);
  }
  // 全部点值校验完成后先提交普通快照，再为其中开启 SOE 的变位点追加事件。
  const size_t sentCount = values.size();
  const bool submitted = link.transport->SendPointValuesWithoutTime(values, kCotSpontaneous, activeOnly);
  if (activeOnly && (!submitted || values.empty())) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模拟周期快照未提交，数据传输未激活或快照为空");
  }
  size_t singleCount = 0;
  for (const auto &pv : values) {
    if (pv.type != IEC104Proto::POINT_TYPE_SINGLE) {
      continue;
    }
    const auto point = link.pointTable.FindByIoa(pv.ioa);
    if (!point) {
      continue;
    }
    if (auto event = reportSinglePointLocked(link, *point, pv, toDataCenterQuality(pv.quality), pv.quality, true)) {
      events.push_back(*event);
    }
    ++singleCount;
  }
  LOG_INFO("IEC104 应用模拟快照: conn_name={}, 提交会话={}, 遥信点数={}, 遥测点数={}, 待写SOE={}",
           connName, submitted, singleCount, sentCount - singleCount, events.size());
  return grpc::Status::OK;
}

grpc::Status LinkManager::ClearSimulationValues(const std::string& connName) {
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return makeNotFound(connName);
  }
  if (!isSlaveStation(it->second.config)) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模拟值仅支持 IEC104 从站链路");
  }
  it->second.simulationValues.clear();
  it->second.simulationPeriodic.Disable();
  LOG_INFO("IEC104 已清除模拟值并恢复 DataCenter 数据路径: conn_name={}", connName);
  return grpc::Status::OK;
}

}  // namespace IEC104
