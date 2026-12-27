#include "ModbusRTULinkManager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AlarmService.h"
#include "Logger.h"
#include "ModbusRTULibInfo.h"
#include "ModbusRegisterBool.hpp"
#include "ThreadUtil.hpp"
#include "mskdsp/Decimal20.hpp"
#include "mskdsp/ModbusTemplateBindings.hpp"

namespace ModbusRTU {
namespace {
using CommunicationState = mskdsp::communication::State;
using mskdsp::alarm::EndReason;
using mskdsp::alarm::Kind;
constexpr std::string_view kAlarmModule = "ModbusRTU";
constexpr uint32_t kAcquisitionAlarmThreshold = 3;
constexpr uint32_t kSampleNotTopical = DataCenterProto::QUALITY_FLAG_NOT_TOPICAL;
constexpr uint32_t kSampleInvalid = DataCenterProto::QUALITY_FLAG_INVALID | kSampleNotTopical;
constexpr auto kPowerControlWindow = std::chrono::seconds(60);
constexpr size_t kMaxPowerReads = 3;
constexpr unsigned kMissingPowerRoundLimit = 2;

uint32_t readFailureFlags(const grpc::Status& status) {
  return IsReadExceptionStatus(status) ? kSampleInvalid : kSampleNotTopical;
}

int64_t sampleTimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

std::vector<std::string> WithCommunicationTag(std::vector<std::string> tags) {
  tags.emplace_back(mskdsp::communication::kStateTag);
  return tags;
}

constexpr uint32_t kDefaultBaudRate = 9600;
constexpr uint32_t kDefaultDataBits = 8;
constexpr uint32_t kDefaultReadTimeoutMs = 1000;
constexpr uint32_t kDefaultPollIntervalMs = 1000;
constexpr uint32_t kDefaultSerialByteTimeoutMs = 100;
constexpr uint32_t kDefaultSerialFrameTimeoutMs = 100;
constexpr uint32_t kDefaultSerialEstSize = 256;
constexpr uint16_t kMaxReadHoldingRegistersQuantity = 125;
constexpr uint16_t kMaxReadInputRegistersQuantity = 125;
constexpr uint16_t kMaxWriteMultipleRegistersQuantity = 123;
constexpr uint8_t kFunctionReadCoils = 0x01;
constexpr uint8_t kFunctionReadHoldingRegisters = 0x03;
constexpr uint8_t kFunctionReadInputRegisters = 0x04;

using mskdsp::numeric::Decimal20;
using mskdsp::numeric::DecimalError;
using mskdsp::numeric::RoundingMode;

bool isReadRegisterFunction(ModbusRTUProto::FunctionCode function) {
  return function == ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS ||
      function == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS;
}

bool isWriteSingleRegisterFunction(ModbusRTUProto::FunctionCode function) {
  return function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER;
}

bool isWriteSingleCoilFunction(ModbusRTUProto::FunctionCode function) {
  return function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL;
}

bool isWriteMultipleRegistersFunction(ModbusRTUProto::FunctionCode function) {
  return function == ModbusRTUProto::FUNCTION_WRITE_MULTIPLE_REGISTERS;
}

bool isWriteRegisterFunction(ModbusRTUProto::FunctionCode function) {
  return isWriteSingleRegisterFunction(function) || isWriteMultipleRegistersFunction(function);
}

bool isWriteFunction(ModbusRTUProto::FunctionCode function) {
  return isWriteRegisterFunction(function) || isWriteSingleCoilFunction(function);
}

bool isRegisterBoolPoint(const PointTable::Point& point) {
  return point.type == ModbusRTUProto::DATA_TYPE_BOOL && isReadRegisterFunction(point.function) &&
      (point.bitIndex.has_value() || point.enumValue.has_value());
}

uint16_t swapWordBytes(uint16_t value) {
  return static_cast<uint16_t>((value << 8) | (value >> 8));
}

int16_t decodeInt16(uint16_t value, ModbusRTUProto::ByteOrder byteOrder) {
  if (byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
    value = swapWordBytes(value);
  }
  return static_cast<int16_t>(value);
}

uint32_t decodeUint32(uint16_t first,
                      uint16_t second,
                      ModbusRTUProto::WordOrder wordOrder,
                      ModbusRTUProto::ByteOrder byteOrder) {
  if (byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
    first = swapWordBytes(first);
    second = swapWordBytes(second);
  }
  if (wordOrder == ModbusRTUProto::WORD_ORDER_LH) {
    std::swap(first, second);
  }
  return (static_cast<uint32_t>(first) << 16) | static_cast<uint32_t>(second);
}

int32_t decodeInt32(uint16_t first,
                    uint16_t second,
                    ModbusRTUProto::WordOrder wordOrder,
                    ModbusRTUProto::ByteOrder byteOrder) {
  return static_cast<int32_t>(decodeUint32(first, second, wordOrder, byteOrder));
}

std::array<uint16_t, 2> encodeUint32(uint32_t value,
                                     ModbusRTUProto::WordOrder wordOrder,
                                     ModbusRTUProto::ByteOrder byteOrder) {
  uint16_t high = static_cast<uint16_t>((value >> 16) & 0xFFFF);
  uint16_t low = static_cast<uint16_t>(value & 0xFFFF);
  uint16_t first = (wordOrder == ModbusRTUProto::WORD_ORDER_LH) ? low : high;
  uint16_t second = (wordOrder == ModbusRTUProto::WORD_ORDER_LH) ? high : low;
  if (byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
    first = swapWordBytes(first);
    second = swapWordBytes(second);
  }
  return {first, second};
}

bool hasUsableMqttConfig(const ModbusRTUProto::MqttConfig& config) {
  return !config.host().empty() && config.port() != 0 && !config.client_id().empty();
}

std::expected<Decimal20, DecimalError> pointValueToDecimal(
    const DataCenterProto::PointValue& value) {
  switch (value.kind_case()) {
    case DataCenterProto::PointValue::kDoubleValue:
      return Decimal20::FromDouble(value.double_value());
    case DataCenterProto::PointValue::kIntValue:
      return Decimal20::FromInt64(value.int_value());
    case DataCenterProto::PointValue::kBoolValue:
      return Decimal20::FromInt64(value.bool_value() ? 1 : 0);
    case DataCenterProto::PointValue::kDecimalValue:
      return Decimal20::Parse(value.decimal_value());
    default:
      return std::unexpected(DecimalError::kInvalidFormat);
  }
}

std::expected<Decimal20, DecimalError> engineeringFromRaw(
    int64_t raw, const Decimal20& scale, const Decimal20& offset) {
  auto rawDecimal = Decimal20::FromInt64(raw);
  if (!rawDecimal.has_value()) {
    return std::unexpected(rawDecimal.error());
  }
  return mskdsp::numeric::ApplyEngineering(*rawDecimal, scale, offset);
}

grpc::Status assignEngineeringFromRaw(
    int64_t raw, const Decimal20& scale, const Decimal20& offset,
    Decimal20* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "工程量换算输出不能为空");
  }
  const auto engineering = engineeringFromRaw(raw, scale, offset);
  if (!engineering.has_value()) {
    return grpc::Status(
        grpc::StatusCode::OUT_OF_RANGE,
        std::format("工程量换算超出 Decimal20 范围: {}",
                    mskdsp::numeric::DecimalErrorMessage(
                        engineering.error())));
  }
  *out = *engineering;
  return grpc::Status::OK;
}

// 普通点读、显式块和写后回读共用寄存器解码及工程量换算。
grpc::Status decodeNumericRegister(std::string_view connName, const auto& point,
                                    const std::vector<uint16_t>& values, size_t offset, Decimal20* out) {
  if (offset >= values.size() || values.size() - offset < point.regCount) {
    return {grpc::StatusCode::OUT_OF_RANGE, "数值寄存器响应未完整覆盖目标点"};
  }
  const auto first = values[offset];
  int64_t raw = 0;
  if (point.type == ModbusRTUProto::DATA_TYPE_UINT16 && point.regCount == 1) {
    raw = point.byteOrder == ModbusRTUProto::BYTE_ORDER_BA ? swapWordBytes(first) : first;
  } else if (point.type == ModbusRTUProto::DATA_TYPE_INT16 && point.regCount == 1) {
    raw = decodeInt16(first, point.byteOrder);
  } else if (point.type == ModbusRTUProto::DATA_TYPE_UINT32 && point.regCount == 2) {
    raw = decodeUint32(first, values[offset + 1], point.wordOrder, point.byteOrder);
  } else if (point.type == ModbusRTUProto::DATA_TYPE_INT32 && point.regCount == 2) {
    raw = decodeInt32(first, values[offset + 1], point.wordOrder, point.byteOrder);
  } else {
    return {grpc::StatusCode::INVALID_ARGUMENT, "寄存器点位类型与数量不匹配"};
  }
  LOG_DEBUG("ModbusRTU 读取数值寄存器: conn_name={}, tag={}, type={}, raw={}, word_order={}, byte_order={}",
            connName, point.tag, static_cast<int>(point.type), raw, static_cast<int>(point.wordOrder),
            static_cast<int>(point.byteOrder));
  return assignEngineeringFromRaw(raw, point.scale, point.offset, out);
}

grpc::Status readNumericRegister(Bus& bus, BusTarget target, const PointTable::Point& point,
                                 uint16_t start, uint16_t quantity, size_t offset,
                                 Decimal20* out, bool& decodeFailed) {
  std::vector<uint16_t> values;
  auto status = point.function == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS
      ? bus.ReadInputRegisters(target, start, quantity, &values)
      : bus.ReadHoldingRegisters(target, start, quantity, &values);
  if (!status.ok()) return status;
  if (values.size() != quantity) return {grpc::StatusCode::UNAVAILABLE, "寄存器响应数量异常"};
  status = decodeNumericRegister(target.connName, point, values, offset, out);
  decodeFailed = !status.ok();
  return status;
}

template <std::integral Integer>
std::expected<Integer, DecimalError> quantizeRegister(
    const Decimal20& raw) {
  const auto minimum = Decimal20::FromInt64(
      static_cast<int64_t>(std::numeric_limits<Integer>::min()));
  const auto maximum = Decimal20::FromInt64(
      static_cast<int64_t>(std::numeric_limits<Integer>::max()));
  if (!minimum.has_value() || !maximum.has_value() ||
      raw < *minimum || raw > *maximum) {
    return std::unexpected(DecimalError::kIntegerOverflow);
  }
  return raw.ToInteger<Integer>(RoundingMode::kHalfAwayFromZero);
}

grpc::Status makeNotFound(const std::string& connName) {
  return grpc::Status(grpc::StatusCode::NOT_FOUND, std::format("未找到链路: {}", connName));
}

grpc::Status makeStopping(const std::string& connName) {
  return {grpc::StatusCode::FAILED_PRECONDITION, std::format("链路正在停止或删除，请等待操作完成: {}", connName)};
}

bool renamePersistedLinkConfig(ModbusRTUProto::LinksConfig* config,
                               const std::string& oldConnName,
                               const std::string& newConnName) {
  if (config == nullptr) {
    return false;
  }
  for (auto& link : *config->mutable_links()) {
    if (link.config().conn_name() != oldConnName) {
      continue;
    }
    link.mutable_config()->set_conn_name(newConnName);
    return true;
  }
  return false;
}

void renamePersistedPointTableConfig(ModbusRTUProto::PointTablesConfig* config,
                                     const std::string& oldConnName,
                                     const std::string& newConnName) {
  if (config == nullptr) {
    return;
  }
  for (auto& table : *config->mutable_point_tables()) {
    if (table.conn_name() == oldConnName) {
      table.set_conn_name(newConnName);
      return;
    }
  }
}

std::string formatRegisterWords(const std::vector<uint16_t>& values) {
  if (values.empty()) {
    return {};
  }
  std::string out;
  for (size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      out.append(" ");
    }
    out.append(std::format("0x{:04X}", values[i]));
  }
  return out;
}

// 使用已舍入、尚未调整字序和字节序的寄存器值，避免再次反算或将期望值当成实际写入值。
template <std::integral Integer>
void setWriteGrid(const PointTable::Point& point, Integer raw, DataCenterProto::AgcPowerFeedback* feedback) {
  if (!feedback) return;
  const auto code = static_cast<int64_t>(raw);
  const auto setpoint = engineeringFromRaw(code, point.scale, point.offset);
  const auto step = point.scale.AbsoluteDifference(Decimal20{});
  if (!setpoint || !step || step->IsZero()) {
    LOG_WARNING("ModbusRTU 无法换算有功写点参数，仅回传关联实测: tag={}, 原始码={}", point.tag, code);
    return;
  }
  // 先扩宽再作差，覆盖 INT32 和 UINT32 的全部 4294967295 个步长。
  const auto toMax = static_cast<uint32_t>(static_cast<int64_t>(std::numeric_limits<Integer>::max()) - code);
  const auto toMin = static_cast<uint32_t>(code - static_cast<int64_t>(std::numeric_limits<Integer>::min()));
  const bool reversed = point.scale < Decimal20{};
  auto* grid = feedback->mutable_write_grid();
  grid->set_step_decimal(step->ToFixedString());
  grid->set_setpoint_decimal(setpoint->ToFixedString());
  grid->set_increase_steps(reversed ? toMin : toMax);
  grid->set_decrease_steps(reversed ? toMax : toMin);
}

grpc::Status encodeWriteRegisters(const PointTable::Point& point,
                                  const Decimal20& engValue,
                                  std::vector<uint16_t>* outValues,
                                  DataCenterProto::AgcPowerFeedback* feedback) {
  if (outValues == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "outValues 为空");
  }
  if (!isWriteRegisterFunction(point.function)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "点位不是写寄存器功能码");
  }

  outValues->clear();
  if (point.type == ModbusRTUProto::DATA_TYPE_BOOL) {
    if (point.function != ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "BOOL 仅支持写单寄存器");
    }
    outValues->push_back(engValue.IsZero() ? 0u : 1u);
    return grpc::Status::OK;
  }

  const auto rawValue = mskdsp::numeric::ReverseEngineering(
      engValue, point.scale, point.offset);
  if (!rawValue.has_value()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "工程量反向缩放失败");
  }
  if (point.type == ModbusRTUProto::DATA_TYPE_UINT16) {
    const auto raw = quantizeRegister<uint16_t>(*rawValue);
    if (!raw.has_value()) {
      return grpc::Status(grpc::StatusCode::OUT_OF_RANGE, "UINT16 写入值超出范围");
    }
    setWriteGrid(point, *raw, feedback);
    auto word = *raw;
    if (point.byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
      word = swapWordBytes(word);
    }
    outValues->push_back(word);
    return grpc::Status::OK;
  }
  if (point.type == ModbusRTUProto::DATA_TYPE_INT16) {
    const auto raw = quantizeRegister<int16_t>(*rawValue);
    if (!raw.has_value()) {
      return grpc::Status(grpc::StatusCode::OUT_OF_RANGE, "INT16 写入值超出范围");
    }
    setWriteGrid(point, *raw, feedback);
    auto word = static_cast<uint16_t>(*raw);
    if (point.byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
      word = swapWordBytes(word);
    }
    outValues->push_back(word);
    return grpc::Status::OK;
  }
  if (point.type == ModbusRTUProto::DATA_TYPE_UINT32) {
    const auto raw = quantizeRegister<uint32_t>(*rawValue);
    if (!raw.has_value()) {
      return grpc::Status(grpc::StatusCode::OUT_OF_RANGE, "UINT32 写入值超出范围");
    }
    setWriteGrid(point, *raw, feedback);
    auto words = encodeUint32(*raw, point.wordOrder, point.byteOrder);
    outValues->push_back(words[0]);
    outValues->push_back(words[1]);
    return grpc::Status::OK;
  }
  if (point.type == ModbusRTUProto::DATA_TYPE_INT32) {
    const auto raw = quantizeRegister<int32_t>(*rawValue);
    if (!raw.has_value()) {
      return grpc::Status(grpc::StatusCode::OUT_OF_RANGE, "INT32 写入值超出范围");
    }
    setWriteGrid(point, *raw, feedback);
    auto words = encodeUint32(static_cast<uint32_t>(*raw),
                              point.wordOrder, point.byteOrder);
    outValues->push_back(words[0]);
    outValues->push_back(words[1]);
    return grpc::Status::OK;
  }
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写寄存器点位类型不支持");
}
}  // namespace

mskdsp::agc::WriteTable LinkManager::makeAgcWriteTable(const LinkRuntime& link) {
  const uint32_t base = link.config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE ? 1u : 0u;
  // 本地串口按设备路径区分，MQTT 共用模块级连接，按远端串口标识区分。
  const auto transport = link.config.transport_type();
  const auto& port = transport == ModbusRTUProto::TRANSPORT_SERIAL ? link.config.serial().device() : link.config.serial_port();
  mskdsp::agc::WriteTable table{link.connId, link.config.conn_name(), {}, {}, link.pointTableRevision,
                                std::format("{}/{}/{}", static_cast<int>(transport), link.config.device_id(), port), base};
  if (port.empty()) return table;
  for (const auto& point : link.pointTable.Points()) {
    if (!isWriteRegisterFunction(point.function)) {
      // 与写后优先回读共用解析，显式抄读区间未覆盖的量测不能配对。
      if (PowerRead::Resolve(link.config, point)) table.reads.insert(point.tag);
      continue;
    }
    if (point.scale <= Decimal20{} || point.address < base || point.address - base > 65536u - point.regCount) continue;
    const auto add = [&]<std::integral Integer>(Integer) {
      table.writes.emplace(point.tag, mskdsp::agc::WritePointSpec{
          point.scale, point.offset, std::numeric_limits<Integer>::min(), std::numeric_limits<Integer>::max()});
    };
    switch (point.type) {
      case ModbusRTUProto::DATA_TYPE_UINT16: add(uint16_t{}); break;
      case ModbusRTUProto::DATA_TYPE_INT16: add(int16_t{}); break;
      case ModbusRTUProto::DATA_TYPE_UINT32: add(uint32_t{}); break;
      case ModbusRTUProto::DATA_TYPE_INT32: add(int32_t{}); break;
      default: break;
    }
  }
  return table;
}

void LinkManager::updateAgcWriteTableLocked(const LinkRuntime& link) {
  if (moduleStopping_) return;
  if (!link.pointTableConfigured || link.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
    agcWriteTables_.Erase(link.connId);
    return;
  }
  agcWriteTables_.Upsert(makeAgcWriteTable(link));
}

LinkManager::LinkManager(std::string moduleName,
                         std::filesystem::path configDbPath) :
  dataCenter_(moduleName),
  mqttClient_(std::move(moduleName)),
  mqttStore_(configDbPath),
  linkStore_(configDbPath),
  pointTableStore_(std::move(configDbPath)) {}

LinkManager::~LinkManager() {
  RequestStop();
  std::vector<std::string> connNames;
  {
    std::lock_guard<std::mutex> lock(mu_);
    connNames.reserve(linksByName_.size());
    for (const auto &[connName, _] : linksByName_) {
      connNames.push_back(connName);
    }
  }
  for (const auto &connName : connNames) {
    std::unique_lock mutationLock(pointTableMutationMu_);
    const auto status = stopLink(connName, false, mutationLock);
    if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
      LOG_WARNING("ModbusRTU 管理器析构时停止链路失败: conn_name={}, 原因={}", connName, status.error_message());
    }
  }
}

void LinkManager::RequestStop() {
  struct Signals {
    std::stop_source poll;
    std::stop_source read;
    std::stop_source write;
  };
  std::vector<Signals> pending;
  {
    std::lock_guard lock(mu_);
    if (moduleStopping_) return;
    moduleStopping_ = true;
    restoreProgress_.reset();
    agcWriteTables_.Replace({});
    pending.reserve(linksByName_.size());
    for (auto& [_, link] : linksByName_) {
      // 单独停止中的连接已经移交给对应调用排空，不能再操作其线程对象。
      if (!link.bus) continue;
      if (link.dcCommandQueue) link.dcCommandQueue->Close(true);
      link.commandGate->Close();
      pending.push_back({link.pollThread.get_stop_source(), link.dcCommandReadThread.get_stop_source(),
                         link.dcCommandWriteThread.get_stop_source()});
    }
  }

  // 先让所有排队读退出，再触发订阅的取消回调。回调可能进入 gRPC，不能持有 mu_。
  for (auto& signals : pending) signals.poll.request_stop();
  for (auto& signals : pending) {
    signals.write.request_stop();
    signals.read.request_stop();
  }
  LOG_INFO("ModbusRTU 模块退出已通知全部运行连接停止轮询和命令处理: 连接数={}", pending.size());
}

void LinkManager::PrepareLinkRestore() {
  std::lock_guard lock(mu_);
  if (!moduleStopping_) restoreProgress_.emplace();
}

void LinkManager::LoadPersistedConfig() {
  std::unique_lock mutationLock(pointTableMutationMu_);
  if (!restorePersistedLinks()) {
    std::lock_guard lock(mu_);
    restoreProgress_.reset();
    return;
  }
  mutationLock.unlock();
  TryAutoStartReadyLinks("持久化恢复完成后");
}

bool LinkManager::restorePersistedLinks() {
  {
    std::lock_guard lock(mu_);
    if (moduleStopping_) return false;
    if (!stoppingByName_.empty() || !buses_.empty() || !mqttBuses_.empty()) {
      LOG_WARNING("ModbusRTU 仍有运行中或正在停止的连接，跳过持久化配置重载");
      return false;
    }
    restoreProgress_.emplace();
  }
  const auto started = std::chrono::steady_clock::now();
  LOG_INFO("ModbusRTU 开始加载本地持久化配置");

  {
    ModbusRTUProto::MqttConfig mqttConfig;
    auto status = mqttStore_.Load(&mqttConfig);
    if (!status.ok()) {
      LOG_ERROR("ModbusRTU MQTT 持久化配置加载失败: 原因={}", status.error_message());
    } else if (hasUsableMqttConfig(mqttConfig)) {
      mqttClient_.setConfig(mqttConfig);
      LOG_INFO("ModbusRTU 已加载 MQTT 持久化配置: host={}, port={}, client_id={}",
               mqttConfig.host(),
               mqttConfig.port(),
               mqttConfig.client_id());
    } else {
      LOG_INFO("ModbusRTU 未找到 MQTT 持久化配置");
    }
  }

  ModbusRTUProto::LinksConfig linksConfig;
  auto linksStatus = linkStore_.Load(&linksConfig);
  if (!linksStatus.ok()) {
    LOG_ERROR("ModbusRTU 链路持久化配置加载失败: 原因={}", linksStatus.error_message());
    return false;
  }
  {
    std::lock_guard lock(mu_);
    if (moduleStopping_) return false;
    restoreProgress_->set_total(static_cast<uint32_t>(linksConfig.links_size()));
  }

  ModbusRTUProto::PointTablesConfig pointTablesConfig;
  auto pointTablesStatus = pointTableStore_.Load(&pointTablesConfig);
  if (!pointTablesStatus.ok()) {
    LOG_ERROR("ModbusRTU 点表持久化配置加载失败: 原因={}", pointTablesStatus.error_message());
    return false;
  }
  LOG_INFO("ModbusRTU 持久化配置载入摘要: 链路记录数={}, 点表记录数={}",
           linksConfig.links_size(),
           pointTablesConfig.point_tables_size());

  std::unordered_map<std::string, ModbusRTUProto::PointTable> pointTablesByConn;
  pointTablesByConn.reserve(static_cast<size_t>(pointTablesConfig.point_tables_size()));
  for (const auto& table : pointTablesConfig.point_tables()) {
    pointTablesByConn.emplace(table.conn_name(), table);
  }

  if (linksConfig.links_size() == 0) {
    if (!pointTablesByConn.empty()) {
      LOG_WARNING("ModbusRTU 未找到链路持久化配置，但存在 {} 条点表持久化配置，准备清理孤立点表",
                  pointTablesByConn.size());
      auto saveStatus = savePointTablesConfig(ModbusRTUProto::PointTablesConfig());
      if (!saveStatus.ok()) {
        LOG_ERROR("ModbusRTU 清理孤立点表持久化配置失败: 原因={}", saveStatus.error_message());
      }
    } else {
      LOG_INFO("ModbusRTU 未找到链路持久化配置");
    }
    return false;
  }

  std::unordered_map<std::string, LinkRuntime> restoredLinks;
  std::vector<mskdsp::agc::WriteTable> restoredWriteTables;
  restoredLinks.reserve(static_cast<size_t>(linksConfig.links_size()));
  bool needResaveLinks = false;
  bool needResavePointTables = false;
  std::unordered_set<std::string> pointTablesLeftByDataCenterFailure;

  for (int index = 0; index < linksConfig.links_size(); ++index) {
    {
      std::lock_guard lock(mu_);
      if (moduleStopping_) return false;
      // 进入本条前，前面的记录均已处理，包含校验失败和跳过的记录。
      restoreProgress_->set_processed(static_cast<uint32_t>(index));
    }
    const auto& persistedLink = linksConfig.links(index);
    if (!persistedLink.has_config()) {
      LOG_WARNING("ModbusRTU 跳过空链路持久化记录");
      needResaveLinks = true;
      continue;
    }

    ModbusRTUProto::LinkConfig normalized;
    auto status = normalizeLinkConfig(persistedLink.config(), &normalized);
    if (!status.ok()) {
      LOG_ERROR("ModbusRTU 链路持久化配置非法，已跳过: conn_name={}, 原因={}",
                persistedLink.config().conn_name(),
                status.error_message());
      needResaveLinks = true;
      if (!persistedLink.config().conn_name().empty() &&
          pointTablesByConn.erase(persistedLink.config().conn_name()) > 0) {
        needResavePointTables = true;
      }
      continue;
    }

    size_t persistedPointCount = 0;
    if (auto persistedTableIt = pointTablesByConn.find(normalized.conn_name());
        persistedTableIt != pointTablesByConn.end()) {
      persistedPointCount = static_cast<size_t>(persistedTableIt->second.points_size());
    }
    LOG_INFO("ModbusRTU 开始恢复链路持久化记录: conn_name={}, 持久化conn_id={}, 待删除={}, 持久化点数={}",
             normalized.conn_name(),
             persistedLink.conn_id(),
             persistedLink.pending_delete(),
             persistedPointCount);

    DataCenterProto::ConnectionInfo connInfo;
    status = dataCenter_.GetOrCreateConnection(normalized.conn_name(), &connInfo);
    if (!status.ok()) {
      if (persistedPointCount > 0) {
        pointTablesLeftByDataCenterFailure.emplace(normalized.conn_name());
      }
      LOG_ERROR("ModbusRTU 恢复链路时获取 DataCenter 连接失败: conn_name={}, 原因={}, 本地点表点数={}",
                normalized.conn_name(),
                status.error_message(),
                persistedPointCount);
      continue;
    }

    LinkRuntime runtime;
    runtime.config = normalized;
    if (normalized.transport_type() == ModbusRTUProto::TRANSPORT_SERIAL) {
      runtime.serialKey = makeSerialKey(normalized.serial());
    } else {
      runtime.mqttKey = makeMqttKey(normalized);
    }
    runtime.connId = connInfo.conn_id();
    runtime.state = persistedLink.pending_delete() ? ModbusRTUProto::LINK_STATE_PENDING_DELETE
                                                   : ModbusRTUProto::LINK_STATE_STOPPED;

    size_t pointCount = 0;
    auto tableIt = pointTablesByConn.find(normalized.conn_name());
    if (tableIt != pointTablesByConn.end()) {
      PointTable pointTable;
      status = pointTable.Upsert(tableIt->second.points(), true);
      for (const auto& point : tableIt->second.points()) {
        if (point.tag() == mskdsp::communication::kStateTag) {
          status = {grpc::StatusCode::INVALID_ARGUMENT, "普通点表禁止占用通信状态系统标签"};
          break;
        }
      }
      if (!status.ok()) {
        LOG_ERROR("ModbusRTU 恢复点表失败，已跳过该点表: conn_name={}, 原因={}",
                  normalized.conn_name(),
                  status.error_message());
        needResavePointTables = true;
      } else {
        runtime.pointTable = std::move(pointTable);
        runtime.pointTableRevision = std::max<uint64_t>(1, tableIt->second.revision());
        runtime.templateBindingsJson = tableIt->second.template_bindings_json();
        pointCount = static_cast<size_t>(tableIt->second.points_size());
        runtime.pointTableConfigured = pointCount > 0;
        if (!runtime.pointTableConfigured) {
          LOG_WARNING("ModbusRTU 恢复到空点表，链路将保持已停止等待后续补全: conn_name={}",
                      normalized.conn_name());
        }
      }
      pointTablesByConn.erase(tableIt);
    } else {
      LOG_WARNING("ModbusRTU 恢复链路时未找到对应点表，链路将保持已停止等待后续补全: conn_name={}",
                  normalized.conn_name());
    }

    auto syncStatus = dataCenter_.UpsertConnTags(runtime.connId, WithCommunicationTag(runtime.pointTable.Tags()), true);
    if (!syncStatus.ok()) {
      LOG_ERROR("ModbusRTU 恢复链路时同步 DataCenter 连接标签注册表失败: conn_name={}, conn_id={}, 原因={}",
                normalized.conn_name(),
                runtime.connId,
                syncStatus.error_message());
    } else if (runtime.pointTableConfigured && runtime.state != ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
      restoredWriteTables.push_back(makeAgcWriteTable(runtime));
    }

    if (persistedLink.conn_id() != 0 && persistedLink.conn_id() != runtime.connId) {
      LOG_WARNING("ModbusRTU 恢复链路时发现 conn_id 已变化: conn_name={}, 持久化conn_id={}, 当前conn_id={}",
                  normalized.conn_name(),
                  persistedLink.conn_id(),
                  runtime.connId);
      needResaveLinks = true;
    }

    publishCommunicationState(runtime.connId, CommunicationState::Stopped);
    restoredLinks[normalized.conn_name()] = std::move(runtime);
    LOG_INFO("ModbusRTU 已恢复链路配置: conn_name={}, conn_id={}, 点数={}, 状态={}",
             normalized.conn_name(),
             connInfo.conn_id(),
             pointCount,
             persistedLink.pending_delete() ? "待删除" : "已停止");
  }

  for (const auto& [connName, _] : pointTablesByConn) {
    auto tableIt = pointTablesByConn.find(connName);
    const size_t pointCount = tableIt == pointTablesByConn.end() ? 0u : static_cast<size_t>(tableIt->second.points_size());
    const bool leftByDataCenterFailure = pointTablesLeftByDataCenterFailure.contains(connName);
    LOG_WARNING("ModbusRTU 点表持久化配置未进入本次恢复快照: conn_name={}, 点数={}, 原因={}",
                connName,
                pointCount,
                leftByDataCenterFailure ? "链路恢复阶段获取 DataCenter 连接失败" : "未找到对应链路");
    if (leftByDataCenterFailure) {
      LOG_WARNING("ModbusRTU 因 DataCenter 未就绪保留点表目标配置，禁止本次恢复回写空快照: conn_name={}", connName);
      continue;
    }
    needResavePointTables = true;
  }

  ModbusRTUProto::LinksConfig linksSnapshot;
  ModbusRTUProto::PointTablesConfig pointTablesSnapshot;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (moduleStopping_) return false;
    linksByName_ = std::move(restoredLinks);
    restoreProgress_.reset();
    agcWriteTables_.Replace(std::move(restoredWriteTables));
    buses_.clear();
    mqttBuses_.clear();
    pendingCreateByName_.clear();
    linksSnapshot = dumpLinksConfigLocked();
    pointTablesSnapshot = dumpPointTablesConfigLocked();
  }

  if (needResaveLinks) {
    auto status = saveLinksConfig(linksSnapshot);
    if (!status.ok()) {
      LOG_ERROR("ModbusRTU 清理链路持久化配置失败: 原因={}", status.error_message());
    }
  }
  if (needResavePointTables) {
    LOG_WARNING("ModbusRTU 本次恢复将回写点表持久化配置: 恢复后链路数={}, 回写点表记录数={}",
                linksSnapshot.links_size(),
                pointTablesSnapshot.point_tables_size());
    auto status = savePointTablesConfig(pointTablesSnapshot);
    if (!status.ok()) {
      LOG_ERROR("ModbusRTU 清理点表持久化配置失败: 原因={}", status.error_message());
    }
  }

  LOG_INFO("ModbusRTU 本地持久化配置加载完成: 链路数={}, 处理记录数={}, 耗时={}毫秒",
           linksSnapshot.links_size(), linksConfig.links_size(),
           std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
  return true;
}

void LinkManager::setDataCenterServerAddress(std::string address) {
  dataCenter_.setServerAddress(std::move(address));
}

void LinkManager::setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub) {
  dataCenter_.setStub(std::move(stub));
}

void LinkManager::setMqttStub(std::shared_ptr<MQTTManagerProto::MQTTManagerService::StubInterface> stub) {
  mqttClient_.setStub(std::move(stub));
  LOG_INFO("ModbusRTU 已设置 MQTT Stub");
}

grpc::Status LinkManager::UpdateConfig(const ModbusRTUProto::UpdateConfigRequest& request,
                                       ModbusRTUProto::UpdateConfigResponse* response) {
  if (response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  if (!request.has_mqtt()) {
    response->set_ok(false);
    response->set_message("MQTT 配置为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "MQTT 配置为空");
  }
  const auto& mqtt = request.mqtt();
  if (mqtt.host().empty() || mqtt.port() == 0 || mqtt.client_id().empty()) {
    response->set_ok(false);
    response->set_message("MQTT 连接参数不完整");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "MQTT 连接参数不完整");
  }
  mqttClient_.setConfig(mqtt);
  auto status = mqttStore_.Save(mqtt);
  if (!status.ok()) {
    response->set_ok(false);
    response->set_message("MQTT 配置落盘失败");
    LOG_ERROR("ModbusRTU MQTT 配置落盘失败: host={}, port={}, client_id={}, 原因={}",
              mqtt.host(),
              mqtt.port(),
              mqtt.client_id(),
              status.error_message());
    return status;
  }
  LOG_INFO("ModbusRTU MQTT 配置已落盘: host={}, port={}, client_id={}",
           mqtt.host(),
           mqtt.port(),
           mqtt.client_id());
  response->set_ok(true);
  response->set_message("MQTT 配置更新成功");
  LOG_INFO("ModbusRTU MQTT 配置更新成功，当前不会自动启动链路连接功能，等待显式调用 StartLink");
  return grpc::Status::OK;
}

grpc::Status LinkManager::GetConfig(ModbusRTUProto::GetConfigResponse* response) const {
  if (response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  response->Clear();

  ModbusRTUProto::MqttConfig mqtt;
  if (!mqttClient_.getConfig(&mqtt)) {
    response->set_configured(false);
    response->set_message("MQTT 配置未配置");
    LOG_INFO("ModbusRTU MQTT 配置查询结果: configured=false, 原因=未配置");
    return grpc::Status::OK;
  }
  if (!hasUsableMqttConfig(mqtt)) {
    response->set_configured(false);
    response->set_message("MQTT 配置不完整");
    LOG_WARNING("ModbusRTU MQTT 配置查询结果: configured=false, 原因=配置不完整");
    return grpc::Status::OK;
  }

  *response->mutable_mqtt() = mqtt;
  response->set_configured(true);
  response->set_message("MQTT 配置已配置");
  LOG_INFO("ModbusRTU MQTT 配置查询成功: host={}, port={}, client_id={}",
           mqtt.host(),
           mqtt.port(),
           mqtt.client_id());
  return grpc::Status::OK;
}

size_t LinkManager::SerialKeyHash::operator()(const SerialKey& key) const {
  std::hash<std::string> strHash;
  size_t seed = strHash(key.device);
  seed ^= static_cast<size_t>(key.baudRate) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.dataBits) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.parity) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.stopBits) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.readTimeoutMs) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  return seed;
}

size_t LinkManager::MqttKeyHash::operator()(const MqttKey& key) const {
  std::hash<std::string> strHash;
  size_t seed = strHash(key.serialPort);
  seed ^= static_cast<size_t>(key.baudRate) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.dataBits) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.parity) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.stopBits) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.requestTimeoutMs) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.byteTimeoutMs) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.frameTimeoutMs) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  seed ^= static_cast<size_t>(key.estSize) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  return seed;
}

grpc::Status LinkManager::validateConnName(const std::string& connName) {
  if (connName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::normalizeLinkConfig(const ModbusRTUProto::LinkConfig& config, ModbusRTUProto::LinkConfig* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (config.conn_name().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }
  if (!config.has_serial()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial 配置不能为空");
  }
  *out = config;
  auto* serial = out->mutable_serial();
  if (out->transport_type() == ModbusRTUProto::TRANSPORT_UNSPECIFIED) {
    out->set_transport_type(ModbusRTUProto::TRANSPORT_SERIAL);
  }
  if (serial->baud_rate() == 0) {
    serial->set_baud_rate(kDefaultBaudRate);
  }
  if (serial->data_bits() == 0) {
    serial->set_data_bits(kDefaultDataBits);
  }
  if (serial->parity() == ModbusRTUProto::PARITY_UNSPECIFIED) {
    serial->set_parity(ModbusRTUProto::PARITY_NONE);
  }
  if (serial->stop_bits() == ModbusRTUProto::STOP_BITS_UNSPECIFIED) {
    serial->set_stop_bits(ModbusRTUProto::STOP_BITS_ONE);
  }
  if (out->poll_interval_ms() == 0) {
    out->set_poll_interval_ms(kDefaultPollIntervalMs);
  }
  if (out->address_base() == ModbusRTUProto::ADDRESS_BASE_UNSPECIFIED) {
    out->set_address_base(ModbusRTUProto::ADDRESS_BASE_ZERO);
  }
  if (out->transport_type() == ModbusRTUProto::TRANSPORT_SERIAL) {
    if (serial->device().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "TRANSPORT_SERIAL 要求 serial.device 不能为空");
    }
    if (serial->read_timeout_ms() == 0) {
      serial->set_read_timeout_ms(kDefaultReadTimeoutMs);
    }
  } else if (out->transport_type() == ModbusRTUProto::TRANSPORT_MQTT_UART ||
             out->transport_type() == ModbusRTUProto::TRANSPORT_MQTT) {
    out->set_transport_type(ModbusRTUProto::TRANSPORT_MQTT_UART);
    if (out->serial_port().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "TRANSPORT_MQTT_UART 要求 serial_port 不能为空");
    }
    if (out->request_timeout_ms() == 0) {
      out->set_request_timeout_ms(MqttClient::kDefaultRequestTimeoutMs);
      LOG_INFO("ModbusRTU MQTT UART 使用默认请求超时: conn_name={}, serial_port={}, 超时={}毫秒",
               out->conn_name(), out->serial_port(), out->request_timeout_ms());
    }
    if (out->serial_byte_timeout_ms() == 0) {
      out->set_serial_byte_timeout_ms(kDefaultSerialByteTimeoutMs);
    }
    if (out->serial_frame_timeout_ms() == 0) {
      out->set_serial_frame_timeout_ms(kDefaultSerialFrameTimeoutMs);
    }
    if (out->serial_est_size() == 0) {
      out->set_serial_est_size(kDefaultSerialEstSize);
    }
  } else {
    return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "暂不支持该传输类型");
  }

  if (serial->data_bits() < 5 || serial->data_bits() > 8) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.data_bits 必须在 [5,8] 范围内");
  }
  if (serial->parity() != ModbusRTUProto::PARITY_NONE &&
      serial->parity() != ModbusRTUProto::PARITY_ODD &&
      serial->parity() != ModbusRTUProto::PARITY_EVEN) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.parity 非法");
  }
  if (serial->stop_bits() != ModbusRTUProto::STOP_BITS_ONE &&
      serial->stop_bits() != ModbusRTUProto::STOP_BITS_TWO) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.stop_bits 非法");
  }
  if (out->transport_type() == ModbusRTUProto::TRANSPORT_SERIAL && serial->read_timeout_ms() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.read_timeout_ms 不能为空");
  }
  if (out->poll_interval_ms() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "poll_interval_ms 不能为空");
  }
  if (out->address_base() != ModbusRTUProto::ADDRESS_BASE_ZERO &&
      out->address_base() != ModbusRTUProto::ADDRESS_BASE_ONE) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "address_base 非法");
  }
  if (out->device_id() == 0 || out->device_id() > 247) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "设备地址(device_id) 必须在 [1,247] 范围内");
  }
  if (out->has_read_plan()) {
    auto *plan = out->mutable_read_plan();
    if (plan->mode() == ModbusRTUProto::READ_PLAN_MODE_UNSPECIFIED) {
      plan->set_mode(plan->blocks_size() > 0 ? ModbusRTUProto::READ_PLAN_MODE_EXPLICIT
                                             : ModbusRTUProto::READ_PLAN_MODE_POINT);
    }
    if (plan->mode() == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      if (plan->blocks_size() == 0) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks 不能为空");
      }
    } else if (plan->mode() == ModbusRTUProto::READ_PLAN_MODE_POINT) {
      if (plan->blocks_size() > 0) {
        LOG_INFO("ModbusRTU 逐点抄读保留显式区间配置但不会使用: conn_name={}, blocks={}",
                 out->conn_name(),
                 plan->blocks_size());
      }
    } else {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.mode 非法");
    }

    // POINT 模式也校验并保留区间，避免切回 EXPLICIT 模式时才发现配置无效。
    for (const auto &block : plan->blocks()) {
      if (block.function() == ModbusRTUProto::FUNCTION_UNSPECIFIED) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks.function 不能为空");
      }
      if (block.function() != ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS &&
          block.function() != ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan 仅支持读保持寄存器(0x03)或输入寄存器(0x04)");
      }
      if (block.quantity() == 0) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks.quantity 不能为空");
      }
      const auto maxQuantity =
          block.function() == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS ? kMaxReadInputRegistersQuantity
                                                                            : kMaxReadHoldingRegistersQuantity;
      if (block.quantity() > maxQuantity) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks.quantity 超出上限(125)");
      }
      uint32_t start = block.start();
      if (out->address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
        if (start == 0) {
          return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks.start 不能为 0（address_base=ONE）");
        }
        start -= 1;
      }
      if (start > 0xFFFFu || start + block.quantity() - 1 > 0xFFFFu) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "read_plan.blocks 超出地址范围");
      }
    }
  }
  return grpc::Status::OK;
}

LinkManager::SerialKey LinkManager::makeSerialKey(const ModbusRTUProto::SerialConfig& serial) {
  SerialKey key;
  key.device = serial.device();
  key.baudRate = serial.baud_rate();
  key.dataBits = serial.data_bits();
  key.parity = serial.parity();
  key.stopBits = serial.stop_bits();
  key.readTimeoutMs = serial.read_timeout_ms();
  return key;
}

LinkManager::MqttKey LinkManager::makeMqttKey(const ModbusRTUProto::LinkConfig& config) {
  MqttKey key;
  key.serialPort = config.serial_port();
  key.baudRate = config.serial().baud_rate();
  key.dataBits = config.serial().data_bits();
  key.parity = config.serial().parity();
  key.stopBits = config.serial().stop_bits();
  key.requestTimeoutMs = config.request_timeout_ms();
  key.byteTimeoutMs = config.serial_byte_timeout_ms();
  key.frameTimeoutMs = config.serial_frame_timeout_ms();
  key.estSize = config.serial_est_size();
  return key;
}

grpc::Status LinkManager::fillLinkInfoLocked(const LinkRuntime& link, ModbusRTUProto::LinkInfo* out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  out->Clear();
  *out->mutable_config() = link.config;
  out->set_conn_id(link.connId);
  out->set_state(link.state);
  out->set_last_error(link.lastError);
  out->set_communication_state(link.communicationState);
  return grpc::Status::OK;
}

void LinkManager::publishCommunicationState(uint32_t connId, CommunicationState state) {
  const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  const auto status = dataCenter_.PublishUInt16(connId, mskdsp::communication::kStateTag,
      static_cast<uint16_t>(state), DataCenterProto::QUALITY_GOOD, nowMs);
  if (!status.ok()) {
    LOG_WARNING("ModbusRTU 发布通信状态失败，后续轮询继续重试: conn_id={}, 状态={}, 原因={}",
                connId, static_cast<uint16_t>(state), status.error_message());
  }
}

void LinkManager::setCommunicationState(
    const std::string& connName, uint64_t generation, CommunicationState state) {
  std::shared_ptr<std::mutex> publishMutex;
  {
    std::lock_guard lock(mu_);
    const auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) return;
    publishMutex = it->second.communicationPublishMutex;
  }
  std::lock_guard publishLock(*publishMutex);
  uint32_t connId = 0;
  {
    std::lock_guard lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end() || it->second.communicationGeneration != generation) return;
    const bool running = it->second.state == ModbusRTUProto::LINK_STATE_RUNNING;
    if ((state == CommunicationState::Stopped && running) ||
        (state != CommunicationState::Stopped && !running)) return;
    auto& link = it->second;
    connId = link.connId;
    // 告警与通信心跳使用同一个已完成的轮询结果，入队前校验代次。
    if (state == CommunicationState::Healthy) {
      if (link.acquisitionRecoveryPending) {
        mskdsp::alarm::Close(kAlarmModule, connName, Kind::RtuAcquisition, EndReason::Recovered);
        if (link.failedAcquisitionRounds == kAcquisitionAlarmThreshold) {
          LOG_INFO("ModbusRTU 采集告警恢复: conn_name={}", connName);
        }
        link.acquisitionRecoveryPending = false;
      }
      link.failedAcquisitionRounds = 0;
    } else if (state == CommunicationState::Unhealthy) {
      const bool continuing = link.failedAcquisitionRounds == kAcquisitionAlarmThreshold;
      link.failedAcquisitionRounds = std::min(link.failedAcquisitionRounds + 1, kAcquisitionAlarmThreshold);
      if (link.failedAcquisitionRounds == kAcquisitionAlarmThreshold) {
        const std::string_view detail = link.pollingError.empty() ? "本轮没有有效采样"
                                                                  : std::string_view(link.pollingError);
        mskdsp::alarm::Raise(kAlarmModule, connName, Kind::RtuAcquisition, detail,
                            continuing ? 1 : kAcquisitionAlarmThreshold);
        link.acquisitionRecoveryPending = true;
        if (!continuing) {
          LOG_WARNING("ModbusRTU 采集告警触发: conn_name={}, 失败轮次={}, 原因={}",
                      connName, link.failedAcquisitionRounds, detail);
        }
      }
    }
    const auto localState = state == CommunicationState::Healthy
        ? ModbusRTUProto::COMMUNICATION_STATE_HEALTHY
        : state == CommunicationState::Unhealthy ? ModbusRTUProto::COMMUNICATION_STATE_UNHEALTHY
                                                : ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
    if (link.communicationState != localState) {
      link.communicationState = localState;
      LOG_INFO("ModbusRTU 通信健康状态更新: conn_name={}, 状态={}", connName,
               ModbusRTUProto::CommunicationState_Name(localState));
    }
  }
  // 相同状态也发布，作为独立于普通遥测死区的通信心跳。
  publishCommunicationState(connId, state);
}

ModbusRTUProto::LinksConfig LinkManager::dumpLinksConfigLocked() const {
  ModbusRTUProto::LinksConfig config;
  std::vector<std::string> connNames;
  connNames.reserve(linksByName_.size());
  for (const auto& [connName, _] : linksByName_) {
    connNames.push_back(connName);
  }
  std::sort(connNames.begin(), connNames.end());

  for (const auto& connName : connNames) {
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      continue;
    }
    auto* item = config.add_links();
    *item->mutable_config() = it->second.config;
    item->set_conn_id(it->second.connId);
    item->set_pending_delete(it->second.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE);
  }
  return config;
}

ModbusRTUProto::PointTablesConfig LinkManager::dumpPointTablesConfigLocked() const {
  ModbusRTUProto::PointTablesConfig config;
  std::vector<std::string> connNames;
  connNames.reserve(linksByName_.size());
  for (const auto& [connName, _] : linksByName_) {
    connNames.push_back(connName);
  }
  std::sort(connNames.begin(), connNames.end());

  for (const auto& connName : connNames) {
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      continue;
    }
    ModbusRTUProto::PointTable table;
    it->second.pointTable.ToProto(connName, &table);
    table.set_revision(it->second.pointTableRevision);
    table.set_template_bindings_json(it->second.templateBindingsJson);
    *config.add_point_tables() = std::move(table);
  }
  return config;
}

grpc::Status LinkManager::saveLinksConfig(const ModbusRTUProto::LinksConfig& config) {
  auto status = linkStore_.Save(config);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 链路配置落盘失败: 链路数={}, 原因={}",
              config.links_size(),
              status.error_message());
    return status;
  }
  LOG_INFO("ModbusRTU 链路配置已落盘: 链路数={}", config.links_size());
  return grpc::Status::OK;
}

grpc::Status LinkManager::savePointTablesConfig(const ModbusRTUProto::PointTablesConfig& config) {
  auto status = pointTableStore_.Save(config);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 点表配置落盘失败: 链路数={}, 原因={}",
              config.point_tables_size(),
              status.error_message());
    return status;
  }
  LOG_INFO("ModbusRTU 点表配置已落盘: 链路数={}", config.point_tables_size());
  return grpc::Status::OK;
}

bool LinkManager::isLinkAutoStartReadyLocked(const LinkRuntime& link, std::string* reason) const {
  auto setReason = [reason](std::string text) {
    if (reason != nullptr) {
      *reason = std::move(text);
    }
    return false;
  };

  if (link.state == ModbusRTUProto::LINK_STATE_RUNNING) {
    return setReason("链路已在运行");
  }
  if (link.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
    return setReason("链路处于待删除状态");
  }
  if (link.connId == 0) {
    return setReason("conn_id 无效");
  }
  if (!link.pointTableConfigured) {
    return setReason("链路点表未就绪，当前规则要求链路配置和点表都成功恢复或下发后才启动连接功能");
  }
  if (link.config.transport_type() == ModbusRTUProto::TRANSPORT_MQTT_UART && !mqttClient_.hasConfig()) {
    return setReason("MQTT 全局配置未就绪，当前规则要求 MQTT 配置成功恢复或下发后才启动连接功能");
  }
  if (link.config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
    for (const auto& point : link.pointTable.Points()) {
      if (point.address == 0) {
        return setReason("address_base=ONE 但点表存在 address=0，当前规则不允许启动连接功能");
      }
    }
  }
  return true;
}

grpc::Status LinkManager::maybeAutoStartLink(const std::string& connName, std::string_view trigger) {
  std::string reason;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    if (!isLinkAutoStartReadyLocked(it->second, &reason)) {
      setLastErrorLocked(&it->second, reason, LastErrorSource::kLifecycle);
      LOG_INFO("ModbusRTU 暂不自动启动链路: conn_name={}, 触发来源={}, 原因={}", connName, trigger, reason);
      return grpc::Status::OK;
    }
  }

  LOG_INFO("ModbusRTU 检测到链路已满足最小可运行条件，准备自动启动: conn_name={}, 触发来源={}",
           connName,
           trigger);
  auto status = StartLink(connName);
  if (!status.ok()) {
    LOG_WARNING("ModbusRTU 自动启动链路失败: conn_name={}, 触发来源={}, 原因={}",
                connName,
                trigger,
                status.error_message());
    return status;
  }
  LOG_INFO("ModbusRTU 自动启动链路完成: conn_name={}, 触发来源={}", connName, trigger);
  return grpc::Status::OK;
}

void LinkManager::autoStartEligibleLinks(std::string_view trigger) {
  std::vector<std::string> connNames;
  {
    std::lock_guard<std::mutex> lock(mu_);
    connNames.reserve(linksByName_.size());
    for (const auto& [connName, _] : linksByName_) {
      connNames.emplace_back(connName);
    }
  }
  std::sort(connNames.begin(), connNames.end());
  for (const auto& connName : connNames) {
    {
      std::lock_guard lock(mu_);
      if (moduleStopping_) return;
    }
    (void)maybeAutoStartLink(connName, trigger);
  }
}

void LinkManager::TryAutoStartReadyLinks(std::string_view trigger) {
  autoStartEligibleLinks(trigger);
}

grpc::Status LinkManager::ensureSerialCompatibleLocked(const SerialKey& key, const std::string& connName) const {
  for (const auto& [name, link] : linksByName_) {
    if (name == connName) {
      continue;
    }
    if (link.config.transport_type() != ModbusRTUProto::TRANSPORT_SERIAL) {
      continue;
    }
    if (link.serialKey.device != key.device) {
      continue;
    }
    if (!(link.serialKey == key)) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "串口配置与现有链路冲突");
    }
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::ensureMqttCompatibleLocked(const MqttKey& key, const std::string& connName) const {
  for (const auto& [name, link] : linksByName_) {
    if (name == connName) {
      continue;
    }
    if (link.config.transport_type() != ModbusRTUProto::TRANSPORT_MQTT_UART) {
      continue;
    }
    if (link.mqttKey.serialPort != key.serialPort) {
      continue;
    }
    if (!(link.mqttKey == key)) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "远端串口配置与现有链路冲突");
    }
  }
  return grpc::Status::OK;
}

std::shared_ptr<Bus> LinkManager::acquireSerialBusLocked(const SerialKey& key, const ModbusRTUProto::SerialConfig& serial) {
  auto it = buses_.find(key);
  if (it != buses_.end()) {
    it->second.refCount += 1;
    return it->second.bus;
  }
  auto bus = std::make_shared<SerialBus>(serial, panel_.Observe(serial.device()));
  BusEntry entry;
  entry.bus = bus;
  entry.refCount = 1;
  buses_.emplace(key, std::move(entry));
  return bus;
}

std::shared_ptr<Bus> LinkManager::releaseSerialBusLocked(const SerialKey& key) {
  auto it = buses_.find(key);
  if (it == buses_.end()) {
    return nullptr;
  }
  if (it->second.refCount > 0) {
    it->second.refCount -= 1;
  }
  if (it->second.refCount == 0) {
    auto bus = it->second.bus;
    buses_.erase(it);
    return bus;
  }
  return nullptr;
}

std::shared_ptr<Bus> LinkManager::acquireMqttBusLocked(const MqttKey& key, const ModbusRTUProto::LinkConfig& config,
                                                       bool& reused) {
  auto it = mqttBuses_.find(key);
  // 首次打开和失败回收均在变更锁内完成，后续连接只能看到已打开的总线。
  reused = it != mqttBuses_.end();
  if (reused) {
    it->second.refCount += 1;
    return it->second.bus;
  }
  auto bus = std::make_shared<MqttBus>(config, &mqttClient_);
  BusEntry entry;
  entry.bus = bus;
  entry.refCount = 1;
  mqttBuses_.emplace(key, std::move(entry));
  return bus;
}

std::shared_ptr<Bus> LinkManager::releaseMqttBusLocked(const MqttKey& key) {
  auto it = mqttBuses_.find(key);
  if (it == mqttBuses_.end()) {
    return nullptr;
  }
  if (it->second.refCount > 0) {
    it->second.refCount -= 1;
  }
  if (it->second.refCount == 0) {
    auto bus = it->second.bus;
    mqttBuses_.erase(it);
    return bus;
  }
  return nullptr;
}

bool LinkManager::LatestCommandQueue::Push(PendingWriteCommand command) {
  const auto& update = command.update;
  const auto& tag = update.dst_tag();
  if (tag.empty()) return false;

  std::unique_lock lock(mu_);
  if (closed_) return false;
  const bool marked = update.has_agc_dispatch();
  if (marked) {
    auto& last = (*latestTokenByTag_)[tag];
    if (last == update.agc_dispatch().token()) {
      LOG_DEBUG("ModbusRTU 忽略重复的 AGC 设点快照: tag={}, token={}", tag, last);
      return false;
    }
    last = update.agc_dispatch().token();
  }

  // 重复快照已在上面过滤。任何待处理的新命令都优先于旧命令的重试或补读。
  followUps_.request_stop();
  if (command.powerRead) {
    // 入队时就建立标记，稍后到达的同步手动写也能阻止尚未出队的旧命令追加事务。
    followUps_ = std::stop_source{};
    command.followUps = followUps_;
  }
  bool replaced = false;
  const auto sameSource = [&](uint32_t source, const std::string& sourceTag) {
    return marked && update.agc_dispatch().absolute() && update.src_conn_id() == source &&
           update.src_tag() == sourceTag;
  };
  if (active_ && active_->destinationTag == tag) {
    // 在途写照常收完应答，令牌只撤销尚未发出的旧写或其回读。
    if (active_->canReplace && sameSource(active_->source, active_->sourceTag)) {
      active_->superseded.request_stop();
      ++replacedCount_;
      replaced = true;
    }
    // 不再允许跨来源替换，但停止连接时仍需能够撤销尚未提交的旧写。
    active_->canReplace = false;
  }

  // 仅在同一写点最近一条命令的语义相同时替换，不能跨过增量或其他来源。
  const auto previous = std::find_if(pending_.rbegin(), pending_.rend(), [&](const auto& item) {
    return item.update.dst_tag() == tag;
  });
  if (previous != pending_.rend()) {
    const auto& old = previous->update;
    if ((!marked && !old.has_agc_dispatch()) ||
        (old.has_agc_dispatch() && old.agc_dispatch().absolute() &&
         sameSource(old.src_conn_id(), old.src_tag()))) {
      *previous = std::move(command);
      ++replacedCount_;
      return true;
    }
  }
  // 增量不能按最新值折叠，积压时让订阅读线程等待，避免无界扩张。
  cv_.wait(lock, [this] { return closed_ || pending_.size() < 256; });
  if (closed_) return false;
  pending_.push_back(std::move(command));
  lock.unlock();
  cv_.notify_all();
  return replaced;
}

bool LinkManager::LatestCommandQueue::WaitPop(std::stop_token stopToken, PendingWriteCommand* out, Bus* bus) {
  if (out == nullptr) return false;
  std::unique_lock lock(mu_);
  active_.reset();
  // 只有已就绪的下一笔控制才需要衔接，不能在等待新命令期间阻塞普通采集。
  if (pending_.empty()) out->task.reset();
  if (!cv_.wait(lock, stopToken, [this] { return closed_ || !pending_.empty(); }) || pending_.empty()) {
    return false;
  }
  // 先登记新的写阶段，再通过移动赋值释放旧任务，避免跨命令的普通读写抢占。
  if (bus && pending_.front().powerRead) pending_.front().task = bus->beginAgcWrite();
  *out = std::move(pending_.front());
  pending_.pop_front();
  const auto& update = out->update;
  if (!pending_.empty() || closed_) out->followUps.request_stop();
  if (update.has_agc_dispatch() && update.agc_dispatch().absolute()) {
    out->superseded = std::stop_source{};
    active_.emplace(ActiveAbsolute{update.src_conn_id(), update.src_tag(), update.dst_tag(), out->superseded});
  }
  lock.unlock();
  cv_.notify_all();
  return true;
}

void LinkManager::LatestCommandQueue::Close(bool discardPending) {
  {
    std::lock_guard lock(mu_);
    closed_ = true;
    followUps_.request_stop();
    if (discardPending) {
      pending_.clear();
      if (active_) active_->superseded.request_stop();
    }
  }
  cv_.notify_all();
}

std::stop_source LinkManager::LatestCommandQueue::CurrentFollowUps() const {
  std::lock_guard lock(mu_);
  return followUps_;
}

uint64_t LinkManager::LatestCommandQueue::replacedCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return replacedCount_;
}

void LinkManager::startCommandSubscribeLocked(const std::string& connName, LinkRuntime* link) {
  if (link == nullptr || !link->bus) {
    return;
  }
  if (link->dcCommandReadThread.joinable() || link->dcCommandWriteThread.joinable()) {
    LOG_ERROR("ModbusRTU 启动 DataCenter 命令订阅失败: conn_name={}, 原因=旧命令线程尚未停止", connName);
    return;
  }

  std::vector<PointTable::Point> writePoints;
  std::unordered_map<std::string, PowerRead> powerReads;
  for (const auto& point : link->pointTable.Points()) {
    if (isWriteFunction(point.function)) {
      writePoints.push_back(point);
    } else if (auto read = PowerRead::Resolve(link->config, point)) {
      powerReads.emplace(point.tag, std::move(*read));
    }
  }
  if (writePoints.empty()) {
    LOG_INFO("ModbusRTU 命令订阅无可用写点: conn_name={}", connName);
    return;
  }

  std::vector<std::string> tags;
  tags.reserve(writePoints.size());
  std::unordered_map<std::string, PointTable::Point> pointByTag;
  pointByTag.reserve(writePoints.size());
  for (const auto& point : writePoints) {
    tags.push_back(point.tag);
    pointByTag.emplace(point.tag, point);
  }

  const auto connId = link->connId;
  const auto config = link->config;
  auto bus = link->bus;
  LOG_INFO("ModbusRTU 启动 DataCenter 命令订阅: conn_name={}, conn_id={}, tags={}",
           connName,
           connId,
           tags.size());

  link->dcCommandContext.reset();
  link->dcCommandQueue = std::make_shared<LatestCommandQueue>(link->agcTokenHistory);
  auto commandQueue = link->dcCommandQueue;

  link->dcCommandWriteThread = ModuleManager::StartModuleThread(
      ModbusRTULibInfo.LIB_NAME,
      [this, connName, config, bus, commandQueue, samples = link->pollSamples](std::stop_token st) {
        PendingWriteCommand command;
        while (commandQueue->WaitPop(st, &command, bus.get())) {
          FeedbackWindow window;
          const auto status = executeSubscribedWrite(connName, config, command, bus, *samples, window);
          if (status.error_code() == grpc::StatusCode::CANCELLED && command.powerRead && !window.writeOrder) {
            continue;
          }
          const bool readPower = command.powerRead && window.writeOrder && !st.stop_requested() &&
                                 !command.superseded.stop_requested() && !command.followUps.stop_requested() &&
                                 std::chrono::steady_clock::now() < window.expires;
          if (!status.ok()) {
            updateLastError(connName, status.error_message(), LastErrorSource::kCommand);
            if (command.powerRead) {
              LOG_WARNING("ModbusRTU 有功写未确认: conn_name={}, tag={}, token={}, 安排实测={}, 原因={}",
                          connName, command.update.dst_tag(), command.update.agc_dispatch().token(),
                          readPower, status.error_message());
            } else {
              LOG_WARNING("ModbusRTU 写点失败: conn_name={}, tag={}, 原因={}",
                          connName, command.update.dst_tag(), status.error_message());
            }
          } else {
            clearLastError(connName, LastErrorSource::kCommand);
          }
          if (readPower) {
            readPowerFeedback(connName, config, command, *bus, *samples, std::move(window), st);
          }
        }
        LOG_INFO("ModbusRTU 命令写线程已停止: conn_name={}, 已覆盖旧命令数={}", connName, commandQueue->replacedCount());
      });

  link->dcCommandReadThread = ModuleManager::StartModuleThread(
      ModbusRTULibInfo.LIB_NAME,
      [this, connName, connId, tags, pointByTag, powerReads = std::move(powerReads), commandQueue,
       enabledAtMs = sampleTimeMs()](std::stop_token st) {
        constexpr auto kSubscribeRetryInterval = std::chrono::milliseconds(500);
        std::mutex retryMutex;
        std::condition_variable_any retryCv;
        bool hasAttemptedSubscribe = false;

        while (!st.stop_requested()) {
          auto ctx = std::make_shared<grpc::ClientContext>();
          {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = linksByName_.find(connName);
            if (it == linksByName_.end() ||
                it->second.state != ModbusRTUProto::LINK_STATE_RUNNING ||
                it->second.dcCommandQueue != commandQueue) {
              break;
            }
            it->second.dcCommandContext = ctx;
          }

          std::stop_callback cancelOnStop(st, [ctx]() { ctx->TryCancel(); });
          const bool requestSnapshot = hasAttemptedSubscribe;
          hasAttemptedSubscribe = true;
          auto reader = dataCenter_.Subscribe(ctx.get(), connId, tags, requestSnapshot);
          if (!reader) {
            {
              std::lock_guard<std::mutex> lock(mu_);
              auto it = linksByName_.find(connName);
              if (it != linksByName_.end() && it->second.dcCommandContext == ctx) {
                it->second.dcCommandContext.reset();
              }
            }
            if (st.stop_requested()) {
              break;
            }
            const std::string error = "创建 DataCenter 命令订阅失败";
            LOG_ERROR("ModbusRTU 创建 DataCenter 命令订阅失败，将自动重试: conn_name={}, conn_id={}, tags={}",
                      connName,
                      connId,
                      tags.size());
            updateLastError(connName, error, LastErrorSource::kSubscription);
          } else {
            clearLastError(connName, LastErrorSource::kSubscription);
            DataCenterProto::PointUpdate update;
            while (reader->Read(&update)) {
              if (update.src_conn_id() == connId) {
                continue;
              }
              auto it = pointByTag.find(update.dst_tag());
              if (it == pointByTag.end()) {
                continue;
              }
              PendingWriteCommand command{.point = it->second, .update = update, .powerRead = std::nullopt};
              if (update.has_agc_dispatch()) {
                const auto& dispatch = update.agc_dispatch();
                const auto read = powerReads.find(dispatch.measurement_point());
                if (read != powerReads.end() && dispatch.measurement_conn_id() == connId &&
                    update.dst_conn_id() == connId && update.src_conn_id() != 0 && !update.src_tag().empty() &&
                    dispatch.route_revision() != 0 && !dispatch.token().empty() && !dispatch.measurement_tag().empty() &&
                    isWriteRegisterFunction(it->second.function) && it->second.type != ModbusRTUProto::DATA_TYPE_BOOL) {
                  if (requestSnapshot && update.ts_ms() > 0 && update.ts_ms() < enabledAtMs) {
                    LOG_DEBUG("ModbusRTU 跳过连接启用前的 AGC 设点快照: conn_name={}, token={}", connName, dispatch.token());
                    continue;
                  }
                  command.powerRead = read->second;
                } else {
                  LOG_DEBUG("ModbusRTU 有功关联与本机点表不匹配，沿用普通写: conn_name={}, tag={}, token={}",
                            connName, update.dst_tag(), dispatch.token());
                  command.update.clear_agc_dispatch();
                }
              }
              if (commandQueue->Push(std::move(command))) {
                LOG_DEBUG("ModbusRTU 已用最新值覆盖未执行旧命令: conn_name={}, tag={}", connName, update.dst_tag());
              }
            }

            auto finishStatus = reader->Finish();
            {
              std::lock_guard<std::mutex> lock(mu_);
              auto it = linksByName_.find(connName);
              if (it != linksByName_.end() && it->second.dcCommandContext == ctx) {
                it->second.dcCommandContext.reset();
              }
            }
            if (st.stop_requested()) {
              break;
            }
            if (!finishStatus.ok()) {
              LOG_WARNING("ModbusRTU DataCenter 命令订阅异常结束，将自动重试: conn_name={}, conn_id={}, 错误={}",
                          connName,
                          connId,
                          finishStatus.error_message());
              updateLastError(connName, finishStatus.error_message(), LastErrorSource::kSubscription);
            } else {
              LOG_INFO("ModbusRTU DataCenter 命令订阅已结束，将自动重试: conn_name={}, conn_id={}", connName, connId);
            }
          }

          std::unique_lock<std::mutex> retryLock(retryMutex);
          (void)retryCv.wait_for(retryLock, st, kSubscribeRetryInterval, []() { return false; });
        }
        LOG_INFO("ModbusRTU 命令订阅读线程已停止: conn_name={}", connName);
      });
}

grpc::Status LinkManager::executeSubscribedWrite(const std::string& connName,
                                                 const ModbusRTUProto::LinkConfig& config,
                                                 const PendingWriteCommand& command,
                                                 const std::shared_ptr<Bus>& bus, PollSamples& samples,
                                                 FeedbackWindow& window) {
  const auto& update = command.update;
  if (!command.powerRead) return executeWriteCommand(connName, config, command.point, bus, update, samples, {});

  const auto& dispatch = update.agc_dispatch();
  // 本台排队、写入和回读共用一个窗口。回包和补发均不能延长占用。
  const auto deadline = command.received + kPowerControlWindow;
  window.expires = deadline;
  const auto write = [&](bool retry) {
    WriteAttempt attempt{.stopToken = retry ? command.followUps.get_token() : command.superseded.get_token(),
                         .window = &window, .deadline = deadline};
    auto status = executeWriteCommand(connName, config, command.point, bus, update, samples, attempt);
    if (status.ok()) {
      window.acknowledgedAt = std::chrono::steady_clock::now();
    } else if (!retry && status.error_code() == grpc::StatusCode::CANCELLED && !window.writeOrder &&
               !attempt.stopToken.stop_requested() && std::chrono::steady_clock::now() >= deadline) {
      status = grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "有功首写排队超过 60 秒，未提交");
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - command.received).count();
    LOG_INFO("ModbusRTU AGC 有功写结束: conn_name={}, token={}, 事务序号={}, 成功={}, 收到设点至写结束={}毫秒, 重试={}, 原因={}",
             connName, dispatch.token(), window.writeOrder, status.ok(), elapsed, retry, status.error_message());
    return status;
  };
  auto status = write(false);
  // 仅允许对已提交、结果不确定的绝对设点补发一次。不能重放增量或重试设备明确拒绝的写入。
  if (!dispatch.absolute() || !window.writeOrder ||
      (status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED &&
       status.error_code() != grpc::StatusCode::UNAVAILABLE)) return status;
  auto* lastWrite = samples.writeOrder(command.point.tag);
  if (!lastWrite || lastWrite->load() != window.writeOrder || command.followUps.stop_requested() ||
      std::chrono::steady_clock::now() >= deadline) return status;
  LOG_INFO("ModbusRTU 重试单台有功设点: conn_name={}, tag={}, token={}, 原写序号={}",
           connName, command.point.tag, dispatch.token(), window.writeOrder);
  const auto firstOrder = window.writeOrder;
  auto retry = write(true);
  if (retry.error_code() == grpc::StatusCode::CANCELLED && !window.writeOrder &&
      !command.followUps.stop_requested() && std::chrono::steady_clock::now() >= deadline) {
    LOG_WARNING("ModbusRTU 单台有功重试排队过期，保留首次写失败: conn_name={}, token={}, 原因={}",
                connName, dispatch.token(), status.error_message());
    return status;
  }
  // 重试在提交前遇到传输错误时，仍按确实发出的首写安排实测。撤销和过期不恢复。
  if (!window.writeOrder && retry.error_code() != grpc::StatusCode::CANCELLED &&
      !command.followUps.stop_requested() && lastWrite->load() == firstOrder &&
      std::chrono::steady_clock::now() < deadline) {
    window.writeOrder = firstOrder;
  }
  return retry;
}

grpc::Status LinkManager::executeWriteCommand(const std::string& connName,
                                              const ModbusRTUProto::LinkConfig& config,
                                              const PointTable::Point& point,
                                              std::shared_ptr<Bus> bus,
                                              const DataCenterProto::PointUpdate& update,
                                              PollSamples& samples, const WriteAttempt& attempt) {
  if (!bus) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "总线未就绪");
  }
  if (!isWriteFunction(point.function)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "点位不是 ModbusRTU 可写功能码");
  }

  uint32_t address = point.address;
  if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
    if (address == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "address_base=ONE 但 address 为 0");
    }
    address -= 1;
  }
  if (address > 0xFFFFu) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写点地址超出范围");
  }
  if (point.regCount > 1 && address + point.regCount - 1 > 0xFFFFu) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写点地址范围超出限制");
  }

  const auto engValue = pointValueToDecimal(update.value());
  if (!engValue.has_value()) {
    return grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT,
        std::format("命令点值无法转换为 Decimal20: {}",
                    mskdsp::numeric::DecimalErrorMessage(engValue.error())));
  }

  std::vector<uint16_t> values;
  auto status = grpc::Status::OK;
  BusTarget target{static_cast<uint8_t>(config.device_id()), connName, attempt.stopToken,
                   update.has_agc_dispatch() ? BusPriority::AgcControl : BusPriority::Normal};
  auto* pendingFeedback = attempt.window;
  if (pendingFeedback) {
    // 首写预期序号为 0。重试先保存首写序号，再由串口把本次提交序号写回窗口。
    target.expectedWriteOrder = pendingFeedback->writeOrder;
    target.retryWrite = target.expectedWriteOrder != 0;
    target.transactionOrder = &pendingFeedback->writeOrder;
    target.deadline = attempt.deadline;
  }
  target.lastWriteOrder = samples.writeOrder(point.tag);
  if (isWriteSingleCoilFunction(point.function)) {
    const bool coilValue = !engValue->IsZero();
    attempt.previousFollowUps.request_stop();
    LOG_INFO("ModbusRTU 触发写单线圈: conn_name={}, tag={}, device_id={}, address={}, value={}",
             connName, point.tag, config.device_id(), address, coilValue);
    status = bus->WriteSingleCoil(target, static_cast<uint16_t>(address), coilValue);
    if (status.ok()) {
      LOG_INFO("ModbusRTU 写单线圈成功: conn_name={}, tag={}, address={}, value={}",
               connName, point.tag, address, coilValue);
    }
    return status;
  }
  auto* feedback = pendingFeedback && update.agc_dispatch().absolute() ? &pendingFeedback->feedback : nullptr;
  status = encodeWriteRegisters(point, *engValue, &values, feedback);
  if (!status.ok()) {
    return status;
  }
  if (values.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写寄存器编码结果为空");
  }
  if (point.function == ModbusRTUProto::FUNCTION_WRITE_MULTIPLE_REGISTERS &&
      values.size() > kMaxWriteMultipleRegistersQuantity) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写多寄存器数量不能超过 123");
  }

  if (point.function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER && values.size() != 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写单寄存器编码数量异常");
  }
  // 在手动写排入普通队列之前撤销旧追加事务，防止旧重试借控制优先级超车。
  attempt.previousFollowUps.request_stop();
  if (point.function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER) {
    LOG_INFO("ModbusRTU 触发写单寄存器: conn_name={}, tag={}, device_id={}, address={}, value={}, raw={}",
             connName,
             point.tag,
             config.device_id(),
             address,
             engValue->ToString(),
             formatRegisterWords(values));
    status = bus->WriteSingleRegister(target, static_cast<uint16_t>(address), values.front());
    if (status.ok()) {
      LOG_INFO("ModbusRTU 写单寄存器成功: conn_name={}, tag={}, address={}",
               connName,
               point.tag,
               address);
    }
    return status;
  }

  LOG_INFO("ModbusRTU 触发写多寄存器: conn_name={}, tag={}, device_id={}, address={}, quantity={}, value={}, raw={}",
           connName,
           point.tag,
           config.device_id(),
           address,
           values.size(),
           engValue->ToString(),
           formatRegisterWords(values));
  status = bus->WriteMultipleRegisters(target, static_cast<uint16_t>(address), values);
  if (status.ok()) {
    LOG_INFO("ModbusRTU 写多寄存器成功: conn_name={}, tag={}, address={}, quantity={}",
             connName,
             point.tag,
             address,
             values.size());
  }
  return status;
}

grpc::Status LinkManager::ExecuteCommand(
    const DataCenterProto::ExecuteCommandRequest& request,
    DataCenterProto::ExecuteCommandResponse* response) {
  if (response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response 为空");
  }
  response->Clear();
  if (!request.has_dst()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst 不能为空");
  }
  if (request.dst().conn_id() == 0 && request.dst().conn_name().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst.conn_id 和 dst.conn_name 不能同时为空");
  }
  if (request.dst().tag().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst.tag 不能为空");
  }
  if (!request.dst().module_name().empty() && request.dst().module_name() != ModbusRTULibInfo.LIB_NAME) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst.module_name 不是 ModbusRTU");
  }
  if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }
  *response->mutable_dst() = request.dst();

  const auto requestedDecimal = pointValueToDecimal(request.value());
  if (!requestedDecimal.has_value()) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
    response->set_reason(std::format(
        "命令点值无法转换为 Decimal20: {}",
        mskdsp::numeric::DecimalErrorMessage(requestedDecimal.error())));
    return grpc::Status::OK;
  }
  const auto requestedValue = requestedDecimal->ToDouble();
  if (!requestedValue.has_value()) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
    response->set_reason("命令点值超出兼容响应字段范围");
    return grpc::Status::OK;
  }
  response->set_requested_value(*requestedValue);
  response->set_requested_value_decimal(requestedDecimal->ToFixedString());

  std::string connName;
  ModbusRTUProto::LinkConfig config;
  PointTable::Point point;
  std::shared_ptr<Bus> bus;
  std::shared_ptr<CommandGate> commandGate;
  std::shared_ptr<PollSamples> samples;
  WriteAttempt attempt;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto linkIt = linksByName_.end();
    if (!request.dst().conn_name().empty()) {
      linkIt = linksByName_.find(request.dst().conn_name());
    } else {
      linkIt = std::find_if(linksByName_.begin(), linksByName_.end(), [&](const auto& entry) {
        return entry.second.connId == request.dst().conn_id();
      });
    }
    if (linkIt == linksByName_.end()) {
      response->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
      response->set_reason("未找到目的 ModbusRTU 链路");
      return grpc::Status::OK;
    }

    auto& link = linkIt->second;
    connName = linkIt->first;
    if (request.dst().conn_id() != 0 && request.dst().conn_id() != link.connId) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
      response->set_reason("目的连接名称与 conn_id 不一致");
      return grpc::Status::OK;
    }
    response->mutable_dst()->set_conn_id(link.connId);
    response->mutable_dst()->set_conn_name(connName);
    response->mutable_dst()->set_module_name("ModbusRTU");
    if (link.state != ModbusRTUProto::LINK_STATE_RUNNING || !link.bus) {
      response->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
      response->set_reason("ModbusRTU 链路未运行");
      return grpc::Status::OK;
    }

    auto pointOpt = link.pointTable.FindByTag(request.dst().tag());
    if (!pointOpt.has_value() || !isWriteFunction(pointOpt->function)) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
      response->set_reason("目的点不存在或不是 ModbusRTU 可写点");
      return grpc::Status::OK;
    }
    config = link.config;
    point = *pointOpt;
    bus = link.bus;
    samples = link.pollSamples;
    std::lock_guard<std::mutex> gateLock(link.commandGate->mu);
    if (!link.commandGate->accepting) {
      response->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
      response->set_reason("ModbusRTU 链路正在停止");
      return grpc::Status::OK;
    }
    link.commandGate->active += 1;
    commandGate = link.commandGate;
    if (link.dcCommandQueue) attempt.previousFollowUps = link.dcCommandQueue->CurrentFollowUps();
  }

  struct CommandCompletion {
    std::shared_ptr<CommandGate> gate;
    ~CommandCompletion() {
      if (!gate) {
        return;
      }
      std::lock_guard<std::mutex> lock(gate->mu);
      if (gate->active > 0) {
        gate->active -= 1;
      }
      if (gate->active == 0) {
        gate->cv.notify_all();
      }
    }
  } completion{commandGate};

  DataCenterProto::PointUpdate update;
  update.set_src_conn_id(request.src().conn_id());
  update.set_src_tag(request.src().tag());
  update.set_dst_conn_id(response->dst().conn_id());
  update.set_dst_tag(request.dst().tag());
  update.mutable_value()->CopyFrom(request.value());
  update.set_ts_ms(request.ts_ms());
  update.set_quality(request.quality());

  LOG_INFO("ModbusRTU 收到同步写命令: conn_name={}, conn_id={}, tag={}, value={}, request_id={}",
           connName,
           response->dst().conn_id(),
           point.tag,
           requestedDecimal->ToString(),
           request.request_id());
  auto status = executeWriteCommand(connName, config, point, bus, update, *samples, attempt);
  if (!status.ok()) {
    updateLastError(connName, status.error_message(), LastErrorSource::kCommand);
    if (status.error_code() == grpc::StatusCode::INVALID_ARGUMENT ||
        status.error_code() == grpc::StatusCode::OUT_OF_RANGE) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
      response->set_reason("ModbusRTU 写命令参数非法: " + status.error_message());
    } else if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
      response->set_status(DataCenterProto::COMMAND_TIMEOUT);
      response->set_reason("ModbusRTU 写命令执行超时: " + status.error_message());
    } else if (status.error_code() == grpc::StatusCode::UNAVAILABLE) {
      response->set_status(DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
      response->set_reason("ModbusRTU 写命令通信失败: " + status.error_message());
    } else if (status.error_code() == grpc::StatusCode::FAILED_PRECONDITION) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
      response->set_reason("ModbusRTU 从站拒绝写命令: " + status.error_message());
    } else {
      response->set_status(DataCenterProto::COMMAND_INTERNAL_ERROR);
      response->set_reason("ModbusRTU 写命令执行失败: " + status.error_message());
    }
    LOG_WARNING("ModbusRTU 同步写命令失败: conn_name={}, tag={}, status={}, 原因={}",
                connName,
                point.tag,
                static_cast<int>(response->status()),
                status.error_message());
    return grpc::Status::OK;
  }

  clearLastError(connName, LastErrorSource::kCommand);

  response->set_status(DataCenterProto::COMMAND_ACCEPTED);
  response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  response->set_reason("ModbusRTU 同步写命令已执行");
  response->set_accepted_value(*requestedValue);
  response->set_accepted_value_decimal(requestedDecimal->ToFixedString());
  LOG_INFO("ModbusRTU 同步写命令执行成功: conn_name={}, conn_id={}, tag={}, value={}",
           connName,
           response->dst().conn_id(),
           point.tag,
           requestedDecimal->ToString());
  return grpc::Status::OK;
}

grpc::Status LinkManager::UpsertLink(const ModbusRTUProto::UpsertLinkRequest& request, ModbusRTUProto::LinkInfo* out) {
  std::lock_guard mutationLock(pointTableMutationMu_);
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (!request.has_config()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "config 不能为空");
  }
  ModbusRTUProto::LinkConfig normalized;
  auto status = normalizeLinkConfig(request.config(), &normalized);
  if (!status.ok()) {
    return status;
  }

  const auto connName = normalized.conn_name();
  if (stoppingByName_.contains(connName)) return makeStopping(connName);
  const auto isSerial = normalized.transport_type() == ModbusRTUProto::TRANSPORT_SERIAL;
  const auto serialKey = isSerial ? makeSerialKey(normalized.serial()) : SerialKey{};
  const auto mqttKey = !isSerial ? makeMqttKey(normalized) : MqttKey{};
  ModbusRTUProto::LinksConfig linksConfig;
  ModbusRTUProto::PointTablesConfig pointTablesConfig;
  ModbusRTUProto::LinkInfo info;

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (request.has_expected_config() && (it == linksByName_.end() || it->second.config.SerializeAsString() != request.expected_config().SerializeAsString())) {
      LOG_WARNING("ModbusRTU 连接配置版本冲突，拒绝覆盖: conn_name={}", connName);
      return {grpc::StatusCode::ABORTED, "连接配置已变化或连接不存在，请重新读取并比对"};
    }
    if (request.has_expected_point_table_revision() && (it == linksByName_.end() || it->second.pointTableRevision != request.expected_point_table_revision())) {
      LOG_WARNING("ModbusRTU 点表版本已变化，拒绝更新或回滚连接配置: conn_name={}, 预期点表版本={}", connName, request.expected_point_table_revision());
      return {grpc::StatusCode::ABORTED, "点表已变化或连接不存在，不能覆盖连接配置，请重新读取并比对"};
    }
    if (it != linksByName_.end()) {
      if (request.create_only()) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }
      if (it->second.state == ModbusRTUProto::LINK_STATE_RUNNING) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新配置前请先停止链路");
      }
      if (it->second.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
      }
      if (isSerial) {
        status = ensureSerialCompatibleLocked(serialKey, connName);
      } else {
        status = ensureMqttCompatibleLocked(mqttKey, connName);
      }
      if (!status.ok()) {
        return status;
      }

      if (it->second.config.SerializeAsString() != normalized.SerializeAsString()) {
        it->second.pollSamples->values.clear();
      }
      it->second.config = normalized;
      updateAgcWriteTableLocked(it->second);
      it->second.serialKey = serialKey;
      it->second.mqttKey = mqttKey;
      it->second.communicationState = ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
      clearLastErrorLocked(&it->second, LastErrorSource::kLifecycle);
      clearLastErrorLocked(&it->second, LastErrorSource::kCommand);
      clearLastErrorLocked(&it->second, LastErrorSource::kSubscription);
      clearLastErrorLocked(&it->second, LastErrorSource::kPolling);
      linksConfig = dumpLinksConfigLocked();
      pointTablesConfig = dumpPointTablesConfigLocked();
      status = fillLinkInfoLocked(it->second, &info);
      if (!status.ok()) {
        return status;
      }
    } else {
      if (pendingCreateByName_.contains(connName)) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
      }
      if (isSerial) {
        status = ensureSerialCompatibleLocked(serialKey, connName);
      } else {
        status = ensureMqttCompatibleLocked(mqttKey, connName);
      }
      if (!status.ok()) {
        return status;
      }
      pendingCreateByName_.insert(connName);
    }
  }

  if (info.has_config()) {
    status = saveLinksConfig(linksConfig);
    if (!status.ok()) {
      return status;
    }
    status = savePointTablesConfig(pointTablesConfig);
    if (!status.ok()) {
      return status;
    }
    LOG_INFO("ModbusRTU 链路配置更新成功，当前不会自动启动链路连接功能，等待显式调用 StartLink: conn_name={}", connName);
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it == linksByName_.end()) {
        return makeNotFound(connName);
      }
      status = fillLinkInfoLocked(it->second, out);
      if (!status.ok()) {
        return status;
      }
    }
    return grpc::Status::OK;
  }

  auto rollbackPendingCreate = [this, &connName]() {
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(connName);
  };

  if (request.create_only()) {
    bool exists = false;
    status = dataCenter_.ConnectionExists(connName, &exists);
    if (!status.ok()) {
      rollbackPendingCreate();
      LOG_ERROR("ModbusRTU 查询 DataCenter 连接失败: conn_name={}, 原因={}", connName, status.error_message());
      return status;
    }
    if (exists) {
      rollbackPendingCreate();
      LOG_WARNING("ModbusRTU 创建连接失败: conn_name={} 已存在于 DataCenter", connName);
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
  }

  DataCenterProto::ConnectionInfo connInfo;
  status = dataCenter_.GetOrCreateConnection(connName, &connInfo);
  if (!status.ok()) {
    rollbackPendingCreate();
    LOG_ERROR("ModbusRTU 获取 DataCenter 连接失败: conn_name={}, 原因={}", connName, status.error_message());
    return status;
  }
  if (connInfo.conn_id() == 0) {
    rollbackPendingCreate();
    LOG_ERROR("ModbusRTU 获取到的 DataCenter conn_id 无效: conn_name={}", connName);
    return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回 conn_id=0");
  }

  status = dataCenter_.UpsertConnTags(connInfo.conn_id(), WithCommunicationTag({}), false);
  if (!status.ok()) {
    rollbackPendingCreate();
    LOG_ERROR("ModbusRTU 创建连接时注册通信状态标签失败: conn_name={}, 原因={}", connName, status.error_message());
    return status;
  }
  publishCommunicationState(connInfo.conn_id(), CommunicationState::Stopped);

  {
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(connName);
    LinkRuntime link;
    link.config = normalized;
    link.serialKey = serialKey;
    link.mqttKey = mqttKey;
    link.connId = connInfo.conn_id();
    link.state = ModbusRTUProto::LINK_STATE_STOPPED;
    link.communicationState = ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
    clearLastErrorLocked(&link, LastErrorSource::kLifecycle);
    auto [it, inserted] = linksByName_.emplace(connName, std::move(link));
    if (!inserted) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
    linksConfig = dumpLinksConfigLocked();
    pointTablesConfig = dumpPointTablesConfigLocked();
    status = fillLinkInfoLocked(it->second, out);
    if (!status.ok()) {
      return status;
    }
  }

  status = saveLinksConfig(linksConfig);
  if (!status.ok()) {
    return status;
  }
  status = savePointTablesConfig(pointTablesConfig);
  if (!status.ok()) {
    return status;
  }
  LOG_INFO("ModbusRTU 链路配置创建成功，当前不会自动启动链路连接功能，等待显式调用 StartLink: conn_name={}", connName);
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    status = fillLinkInfoLocked(it->second, out);
    if (!status.ok()) {
      return status;
    }
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::RenameLink(const std::string& oldConnName,
                                     const std::string& newConnName,
                                     ModbusRTUProto::LinkInfo* out) {
  std::lock_guard mutationLock(pointTableMutationMu_);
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

  if (stoppingByName_.contains(oldConnName)) return makeStopping(oldConnName);
  if (stoppingByName_.contains(newConnName)) return makeStopping(newConnName);
  uint32_t expectedConnId = 0;
  bool reservedRenameName = false;
  ModbusRTUProto::LinksConfig linksConfig;
  ModbusRTUProto::PointTablesConfig pointTablesConfig;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(oldConnName);
    if (it == linksByName_.end()) {
      return makeNotFound(oldConnName);
    }
    if (oldConnName == newConnName) {
      return fillLinkInfoLocked(it->second, out);
    }
    if (linksByName_.contains(newConnName) || pendingCreateByName_.contains(newConnName)) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
    if (it->second.state == ModbusRTUProto::LINK_STATE_RUNNING) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "更新配置前请先停止链路");
    }
    if (it->second.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
    }

    pendingCreateByName_.insert(newConnName);
    reservedRenameName = true;
    expectedConnId = it->second.connId;
    linksConfig = dumpLinksConfigLocked();
    pointTablesConfig = dumpPointTablesConfigLocked();
  }

  auto releaseRenameReservation = [this, &newConnName, &reservedRenameName]() {
    if (!reservedRenameName) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    pendingCreateByName_.erase(newConnName);
    reservedRenameName = false;
  };

  const auto originalLinksConfig = linksConfig;
  const auto originalPointTablesConfig = pointTablesConfig;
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
      LOG_WARNING("ModbusRTU 检测到 DataCenter 连接已提前完成改名，继续收敛本地配置: old_conn_name={}, new_conn_name={}, conn_id={}",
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

  const auto rollbackRenamePersistence = [&] {
    const auto linksRollback = saveLinksConfig(originalLinksConfig);
    const auto pointsRollback = savePointTablesConfig(originalPointTablesConfig);
    DataCenterProto::ConnectionInfo rollbackInfo;
    const auto dcRollback = dataCenter_.RenameConnection(newConnName, oldConnName, &rollbackInfo);
    LOG_WARNING("ModbusRTU 改名落盘失败后已尝试恢复原配置: 原连接名={}, 新连接名={}, 连接恢复={}, 点表恢复={}, 标签连接恢复={}", oldConnName, newConnName, linksRollback.ok(), pointsRollback.ok(), dcRollback.ok());
  };
  status = saveLinksConfig(linksConfig);
  if (!status.ok()) {
    rollbackRenamePersistence();
    releaseRenameReservation();
    return status;
  }
  status = savePointTablesConfig(pointTablesConfig);
  if (!status.ok()) {
    rollbackRenamePersistence();
    releaseRenameReservation();
    return status;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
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

    auto linkNode = linksByName_.extract(oldConnName);
    linkNode.key() = newConnName;
    linkNode.mapped().config.set_conn_name(newConnName);
    linkNode.mapped().connId = connInfo.conn_id();
    auto insertResult = linksByName_.insert(std::move(linkNode));
    if (!insertResult.inserted) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "conn_name 已存在");
    }
    updateAgcWriteTableLocked(insertResult.position->second);
    status = fillLinkInfoLocked(insertResult.position->second, out);
    if (!status.ok()) {
      return status;
    }
  }

  mskdsp::alarm::RenameSource(kAlarmModule, oldConnName, newConnName);
  LOG_INFO("ModbusRTU 链路改名成功: old_conn_name={}, new_conn_name={}, conn_id={}",
           oldConnName,
           newConnName,
           connInfo.conn_id());
  return grpc::Status::OK;
}

grpc::Status LinkManager::GetLink(const std::string& connName, ModbusRTUProto::LinkInfo* out) const {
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

grpc::Status LinkManager::ListLinks(ModbusRTUProto::ListLinksResponse* out, bool countOnly) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::lock_guard<std::mutex> lock(mu_);
  out->Clear();
  if (restoreProgress_) *out->mutable_restore_progress() = *restoreProgress_;
  if (countOnly) {
    out->set_total_links(linksByName_.size());
    return grpc::Status::OK;
  }
  for (const auto& [_, link] : linksByName_) {
    auto* elem = out->add_links();
    fillLinkInfoLocked(link, elem);
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::StartLink(const std::string& connName) {
  std::lock_guard mutationLock(pointTableMutationMu_);
  if (stoppingByName_.contains(connName)) return makeStopping(connName);
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }
  LOG_INFO("ModbusRTU 开始启动链路功能: conn_name={}", connName);

  ModbusRTUProto::LinkConfig config;
  PointTable pointTable;
  uint32_t connId = 0;
  SerialKey serialKey;
  MqttKey mqttKey;
  std::shared_ptr<Bus> bus;

  {
    std::lock_guard<std::mutex> lock(mu_);
    if (moduleStopping_) return {grpc::StatusCode::FAILED_PRECONDITION, "模块正在退出，不能启动连接轮询"};
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    auto& link = it->second;
    if (link.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
    }
    if (link.state == ModbusRTUProto::LINK_STATE_RUNNING) {
      LOG_INFO("ModbusRTU 启动链路功能跳过: conn_name={}, 原因=链路已在运行", connName);
      return grpc::Status::OK;
    }
    std::string reason;
    if (!isLinkAutoStartReadyLocked(link, &reason)) {
      setLastErrorLocked(&link, reason, LastErrorSource::kLifecycle);
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, reason);
    }
    config = link.config;
    pointTable = link.pointTable;
    connId = link.connId;
    serialKey = link.serialKey;
    mqttKey = link.mqttKey;
  }

  if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
    for (const auto& point : pointTable.Points()) {
      if (point.address == 0) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "address_base=ONE 要求 address >= 1");
      }
    }
  }
  const bool isSerial = config.transport_type() == ModbusRTUProto::TRANSPORT_SERIAL;
  if (!isSerial && !mqttClient_.hasConfig()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "MQTT 连接参数未配置");
  }

  bool reusedMqtt = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (isSerial) {
      bus = acquireSerialBusLocked(serialKey, config.serial());
    } else {
      bus = acquireMqttBusLocked(mqttKey, config, reusedMqtt);
    }
  }
  if (reusedMqtt) {
    LOG_INFO("ModbusRTU 复用已打开的 MQTT 串口总线: conn_name={}, serial_port={}", connName, mqttKey.serialPort);
  } else {
    status = bus->Open();
  }
  if (!status.ok()) {
    const auto errorMessage = status.error_message();
    const auto endpoint = isSerial ? config.serial().device() : config.serial_port();
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto released = isSerial ? releaseSerialBusLocked(serialKey) : releaseMqttBusLocked(mqttKey);
      if (released) {
        released->Close();
      }
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        setLastErrorLocked(&it->second, errorMessage, LastErrorSource::kLifecycle);
      }
    }
    LOG_ERROR("ModbusRTU 打开链路失败: conn_name={}, 端点={}, 原因={}", connName, endpoint, errorMessage);
    return status;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (moduleStopping_ || it == linksByName_.end()) {
      auto released = isSerial ? releaseSerialBusLocked(serialKey) : releaseMqttBusLocked(mqttKey);
      if (released) {
        released->Close();
      }
      if (moduleStopping_) return {grpc::StatusCode::FAILED_PRECONDITION, "模块正在退出，不能启动连接轮询"};
      return makeNotFound(connName);
    }
    auto& link = it->second;
    if (link.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
      auto released = isSerial ? releaseSerialBusLocked(serialKey) : releaseMqttBusLocked(mqttKey);
      if (released) {
        released->Close();
      }
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路处于待删除状态");
    }
    if (link.state == ModbusRTUProto::LINK_STATE_RUNNING) {
      auto released = isSerial ? releaseSerialBusLocked(serialKey) : releaseMqttBusLocked(mqttKey);
      if (released) {
        released->Close();
      }
      LOG_INFO("ModbusRTU 启动链路功能跳过: conn_name={}, 原因=链路已在运行", connName);
      return grpc::Status::OK;
    }
    {
      std::lock_guard<std::mutex> gateLock(link.commandGate->mu);
      link.commandGate->accepting = true;
    }
    link.bus = bus;
    link.state = ModbusRTUProto::LINK_STATE_RUNNING;
    const auto generation = ++link.communicationGeneration;
    link.failedAcquisitionRounds = 0;
    link.acquisitionRecoveryPending = true;
    link.communicationState = ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
    clearLastErrorLocked(&link, LastErrorSource::kLifecycle);
    clearLastErrorLocked(&link, LastErrorSource::kCommand);
    clearLastErrorLocked(&link, LastErrorSource::kSubscription);
    clearLastErrorLocked(&link, LastErrorSource::kPolling);
    auto samples = link.pollSamples;
    // 连接重新启用后总线可能已重建，事务序号只在同一轮运行内可比。
    samples->feedbackByTag.clear();
    samples->missedPowerRounds.clear();
    samples->writeOrders.clear();
    // 两种传输都在实际提交时更新同一写点的序号，手动写也能使旧有功回读失效。
    for (const auto& point : pointTable.Points()) {
      if (isWriteRegisterFunction(point.function)) samples->writeOrders.try_emplace(point.tag, 0);
    }
    for (auto& entry : samples->values) entry.second.transactionOrder = 0;
    link.pollThread = ModuleManager::StartModuleThread(
        ModbusRTULibInfo.LIB_NAME,
        [this, connName, connId, generation, config, pointTable, bus, samples](std::stop_token stopToken) {
          pollLoop(connName, connId, generation, config, pointTable, bus, *samples, stopToken);
        });
    startCommandSubscribeLocked(connName, &link);
  }

  if (isSerial) {
    LOG_INFO("ModbusRTU 已启动轮询: conn_name={}, device_id={}, device={}",
             connName,
             config.device_id(),
             config.serial().device());
  } else {
    LOG_INFO("ModbusRTU 已启动 MQTT 透传轮询: conn_name={}, device_id={}, serial_port={}",
             connName,
             config.device_id(),
             config.serial_port());
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::StopLink(const std::string& connName) {
  std::unique_lock mutationLock(pointTableMutationMu_);
  auto status = stopLink(connName, true, mutationLock);
  if (status.ok()) {
    mskdsp::alarm::Close(kAlarmModule, connName, Kind::RtuAcquisition, EndReason::Stopped);
  }
  return status;
}

void LinkManager::CommandGate::Close() {
  {
    std::lock_guard lock(mu);
    accepting = false;
  }
  cv.notify_all();
}

grpc::Status LinkManager::stopLink(const std::string& connName, bool markSamplesNotTopical,
                                    std::unique_lock<std::mutex>& mutationLock) {
  if (stoppingByName_.contains(connName)) return makeStopping(connName);
  uint64_t generation = 0;
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  std::jthread pollThread;
  std::jthread commandReadThread;
  std::jthread commandWriteThread;
  SerialKey serialKey;
  MqttKey mqttKey;
  std::shared_ptr<Bus> bus;
  std::shared_ptr<grpc::ClientContext> commandContext;
  std::shared_ptr<CommandGate> commandGate;
  bool pendingDelete = false;
  uint32_t connId = 0;
  std::shared_ptr<PollSamples> samples;
  ModbusRTUProto::LinkConfig config;

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = linksByName_.find(connName);
    if (it == linksByName_.end()) {
      return makeNotFound(connName);
    }
    stoppingByName_.insert(connName);
    pendingDelete = (it->second.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE);
    commandReadThread = std::move(it->second.dcCommandReadThread);
    commandWriteThread = std::move(it->second.dcCommandWriteThread);
    commandContext = std::move(it->second.dcCommandContext);
    if (it->second.dcCommandQueue) {
      it->second.dcCommandQueue->Close(true);
      it->second.dcCommandQueue.reset();
    }
    pollThread = std::move(it->second.pollThread);
    connId = it->second.connId;
    samples = it->second.pollSamples;
    config = it->second.config;
    serialKey = it->second.serialKey;
    mqttKey = it->second.mqttKey;
    bus = it->second.bus;
    commandGate = it->second.commandGate;
    commandGate->Close();
    it->second.bus.reset();
    generation = ++it->second.communicationGeneration;
    it->second.communicationState = ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
  }

  // 锁外只操作本次取走的线程和资源。保留名称和总线引用，允许其他连接同时增删或复用总线。
  mutationLock.unlock();
  const auto drainStart = std::chrono::steady_clock::now();
  pollThread.request_stop();
  LOG_INFO("ModbusRTU 开始停止轮询并清理链路: conn_name={}", connName);
  if (commandReadThread.joinable()) {
    LOG_INFO("ModbusRTU 停止 DataCenter 命令订阅: conn_name={}", connName);
    commandReadThread.request_stop();
  }
  if (commandContext) {
    commandContext->TryCancel();
  }
  if (commandWriteThread.joinable()) {
    commandWriteThread.request_stop();
  }
  if (commandReadThread.joinable()) {
    commandReadThread.join();
  }
  if (commandWriteThread.joinable()) {
    commandWriteThread.join();
  }

  if (pollThread.joinable()) {
    pollThread.join();
  }
  if (markSamplesNotTopical && !pendingDelete) {
    publishStoppedSamples(connName, connId, *samples);
  }

  if (commandGate) {
    std::unique_lock<std::mutex> gateLock(commandGate->mu);
    commandGate->cv.wait(gateLock, [&commandGate]() { return commandGate->active == 0; });
  }

  const auto drainEnd = std::chrono::steady_clock::now();
  mutationLock.lock();
  const auto relocked = std::chrono::steady_clock::now();
  // 从这里到停止完成（删除时还包括清理和落盘）始终持有变更锁。
  const bool reserved = stoppingByName_.erase(connName) != 0;
  std::shared_ptr<Bus> released;
  {
    std::lock_guard lock(mu_);
    auto it = linksByName_.find(connName);
    if (!reserved || it == linksByName_.end() || it->second.connId != connId ||
        it->second.communicationGeneration != generation) {
      LOG_ERROR("ModbusRTU 停止时连接身份已变化，拒绝清理其他连接: conn_name={}, conn_id={}, 代次={}",
                connName, connId, generation);
      return {grpc::StatusCode::ABORTED, "停止时连接身份已变化"};
    }
    if (bus) {
      released = config.transport_type() == ModbusRTUProto::TRANSPORT_SERIAL
          ? releaseSerialBusLocked(serialKey) : releaseMqttBusLocked(mqttKey);
    }
  }
  if (released) released->Close();
  if (!pendingDelete) {
    std::lock_guard lock(mu_);
    linksByName_.at(connName).state = ModbusRTUProto::LINK_STATE_STOPPED;
  }
  setCommunicationState(connName, generation, CommunicationState::Stopped);
  LOG_INFO("ModbusRTU 轮询和命令已结束: conn_name={}, 锁外等待={}ms, 等待变更锁={}ms",
           connName, std::chrono::duration_cast<std::chrono::milliseconds>(drainEnd - drainStart).count(),
           std::chrono::duration_cast<std::chrono::milliseconds>(relocked - drainEnd).count());

  if (config.transport_type() == ModbusRTUProto::TRANSPORT_SERIAL) {
    LOG_INFO("ModbusRTU 已停止轮询: conn_name={}", connName);
  } else {
    LOG_INFO("ModbusRTU 已停止 MQTT 透传轮询: conn_name={}", connName);
  }
  return grpc::Status::OK;
}

grpc::Status LinkManager::DeleteLink(const std::string& connName) {
  std::unique_lock mutationLock(pointTableMutationMu_);
  auto status = validateConnName(connName);
  if (!status.ok()) {
    return status;
  }

  status = stopLink(connName, false, mutationLock);
  if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
    return status;
  }
  if (status.ok()) {
    mskdsp::alarm::Close(kAlarmModule, connName, Kind::RtuAcquisition, EndReason::Stopped);
  }

  grpc::Status dc = dataCenter_.DeleteConnection(connName);
  if (!dc.ok() && dc.error_code() != grpc::StatusCode::NOT_FOUND) {
    ModbusRTUProto::LinksConfig linksConfig;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        it->second.state = ModbusRTUProto::LINK_STATE_PENDING_DELETE;
        agcWriteTables_.Erase(it->second.connId);
        setLastErrorLocked(&it->second, dc.error_message(), LastErrorSource::kLifecycle);
        linksConfig = dumpLinksConfigLocked();
      }
    }
    if (linksConfig.links_size() > 0) {
      auto saveStatus = saveLinksConfig(linksConfig);
      if (!saveStatus.ok()) {
        return saveStatus;
      }
    }
    return dc;
  }

  ModbusRTUProto::LinksConfig linksConfig;
  ModbusRTUProto::PointTablesConfig pointTablesConfig;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = linksByName_.find(connName); it != linksByName_.end()) {
      agcWriteTables_.Erase(it->second.connId);
      linksByName_.erase(it);
    }
    linksConfig = dumpLinksConfigLocked();
    pointTablesConfig = dumpPointTablesConfigLocked();
  }
  status = saveLinksConfig(linksConfig);
  if (!status.ok()) {
    return status;
  }
  status = savePointTablesConfig(pointTablesConfig);
  if (!status.ok()) {
    return status;
  }
  mskdsp::alarm::DeleteSource(kAlarmModule, connName);
  return grpc::Status::OK;
}

grpc::Status LinkManager::UpsertPointTable(const ModbusRTUProto::UpsertPointTableRequest& request, std::string* savedRevision) {
  std::lock_guard mutationLock(pointTableMutationMu_);
  if (stoppingByName_.contains(request.conn_name())) return makeStopping(request.conn_name());
  auto status = validateConnName(request.conn_name());
  if (!status.ok()) return status;
  if (request.has_template_bindings_json()) {
    if (!request.replace() || !request.has_expected_revision() || request.expected_revision() == 0) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "更新模板来源必须完整替换并提供非零预期版本"};
    }
  }
  for (const auto& point : request.points()) {
    if (point.tag() == mskdsp::communication::kStateTag) {
      LOG_WARNING("ModbusRTU 拒绝普通点占用通信状态系统标签: conn_name={}", request.conn_name());
      return {grpc::StatusCode::INVALID_ARGUMENT, "普通点表禁止占用通信状态系统标签"};
    }
  }
  std::unique_lock lock(mu_);
  auto it = linksByName_.find(request.conn_name());
  if (it == linksByName_.end()) return makeNotFound(request.conn_name());
  auto& link = it->second;
  if (request.has_expected_link_config() && link.config.SerializeAsString() != request.expected_link_config().SerializeAsString()) {
    LOG_WARNING("ModbusRTU 点表保存时连接配置已变化: conn_name={}", request.conn_name());
    return {grpc::StatusCode::ABORTED, "连接配置已变化，请重新读取并比对"};
  }
  if (request.has_template_bindings_json()) {
    status = mskdsp::ValidateTemplateBindings(request.template_bindings_json(), link.config.address_base());
    if (!status.ok()) {
      LOG_WARNING("ModbusRTU 拒绝非法或地址基准不一致的模板来源: conn_name={}, 字节数={}, 原因={}", request.conn_name(), request.template_bindings_json().size(), status.error_message());
      return status;
    }
  }
  if (link.state == ModbusRTUProto::LINK_STATE_RUNNING || link.state == ModbusRTUProto::LINK_STATE_PENDING_DELETE) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "更新点表前请先停止链路，且不能处于待删除状态"};
  }
  if (request.has_expected_revision() && request.expected_revision() != link.pointTableRevision) {
    LOG_WARNING("ModbusRTU 点表版本冲突: conn_name={}, 预期={}, 实际={}", request.conn_name(), request.expected_revision(), link.pointTableRevision);
    return {grpc::StatusCode::ABORTED, "点表已被其他操作修改，请重新读取并比对"};
  }
  if (link.pointTableRevision == std::numeric_limits<uint64_t>::max()) {
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "点表版本已达到上限"};
  }
  PointTable next = link.pointTable;
  status = next.Upsert(request.points(), request.replace());
  if (!status.ok()) return status;
  const auto nextRevision = link.pointTableRevision + 1;
  const auto nextBindings = request.has_template_bindings_json() ? request.template_bindings_json() : link.templateBindingsJson;
  const auto previousPointTablesConfig = dumpPointTablesConfigLocked();
  auto pointTablesConfig = previousPointTablesConfig;
  for (auto& table : *pointTablesConfig.mutable_point_tables()) {
    if (table.conn_name() != request.conn_name()) continue;
    next.ToProto(request.conn_name(), &table);
    table.set_revision(nextRevision);
    table.set_template_bindings_json(nextBindings);
  }
  status = pointTableStore_.Save(pointTablesConfig);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 点表落盘失败，未改动标签和路由并保留原版本: conn_name={}, 版本={}, 原因={}", request.conn_name(), link.pointTableRevision, status.error_message());
    return status;
  }
  const auto connId = link.connId;
  lock.unlock();
  status = dataCenter_.UpsertConnTags(connId, WithCommunicationTag(next.Tags()), true);
  lock.lock();
  if (!status.ok()) {
    const auto rollback = pointTableStore_.Save(previousPointTablesConfig);
    LOG_ERROR("ModbusRTU 标签同步失败，已尝试恢复磁盘点表: conn_name={}, 版本={}, 磁盘恢复成功={}, 同步原因={}, 恢复原因={}", request.conn_name(), link.pointTableRevision, rollback.ok(), status.error_message(), rollback.error_message());
    if (!rollback.ok()) return {grpc::StatusCode::INTERNAL, "标签同步失败且磁盘点表恢复失败，请检查设备配置持久化状态"};
    return status;
  }
  // 保留采样含义未变化的点，清除删除或重新映射的旧值。
  std::erase_if(link.pollSamples->values, [&](const auto& entry) {
    const auto oldPoint = link.pointTable.FindByTag(entry.first);
    const auto newPoint = next.FindByTag(entry.first);
    return !oldPoint || !newPoint || oldPoint->function != newPoint->function ||
           oldPoint->address != newPoint->address || oldPoint->type != newPoint->type ||
           oldPoint->regCount != newPoint->regCount || oldPoint->wordOrder != newPoint->wordOrder ||
           oldPoint->byteOrder != newPoint->byteOrder || oldPoint->scale != newPoint->scale ||
           oldPoint->offset != newPoint->offset || oldPoint->bitIndex != newPoint->bitIndex ||
           oldPoint->enumValue != newPoint->enumValue;
  });
  link.pointTable = std::move(next);
  link.pointTableConfigured = !link.pointTable.Points().empty();
  link.pointTableRevision = nextRevision;
  if (savedRevision) *savedRevision = std::to_string(nextRevision);
  link.templateBindingsJson = nextBindings;
  updateAgcWriteTableLocked(link);
  LOG_INFO("ModbusRTU 点表及来源保存成功，链路内功能保持停止: conn_name={}, 版本={}, 来源字节数={}", request.conn_name(), nextRevision, nextBindings.size());
  return grpc::Status::OK;
}

grpc::Status LinkManager::GetPointTable(const std::string& connName, ModbusRTUProto::PointTable* out,
                                       const ModbusRTUProto::PointPageQuery* page) const {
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
  out->Clear();
  out->set_conn_name(connName);
  out->set_revision(it->second.pointTableRevision);
  out->mutable_page()->set_revision(std::to_string(it->second.pointTableRevision));
  if (!page) out->set_template_bindings_json(it->second.templateBindingsJson);
  return it->second.pointTable.ReadRows(page, out->mutable_points(), out->mutable_page());
}

DataCenterProto::PublishRequest LinkManager::makeSampleUpdate(
    uint32_t connId, const std::string& tag, const PollSample& sample) {
  DataCenterProto::PublishRequest request;
  request.set_conn_id(connId);
  request.set_tag(tag);
  request.set_ts_ms(sample.tsMs);
  request.set_quality_flags(sample.flags);
  if (const auto* value = std::get_if<bool>(&sample.value)) {
    request.mutable_value()->set_bool_value(*value);
  } else {
    request.mutable_value()->set_decimal_value(std::get<Decimal20>(sample.value).ToFixedString());
  }
  return request;
}

void LinkManager::publishStoppedSamples(const std::string& connName, uint32_t connId,
                                        PollSamples& samples) {
  DataCenterProto::BatchPublishRequest request;
  for (auto& [tag, sample] : samples.values) {
    sample.qualityChanged |= (sample.flags & kSampleNotTopical) == 0;
    sample.flags |= kSampleNotTopical;
    if (sample.qualityChanged || sample.publishedFlags != sample.flags) {
      *request.add_points() = makeSampleUpdate(connId, tag, sample);
    }
  }
  if (request.points().empty()) return;
  const auto status = dataCenter_.PublishSamples(request);
  if (!status.ok()) {
    LOG_WARNING("ModbusRTU 停止时发布采集品质失败: conn_name={}, 点数={}, 原因={}",
                connName, request.points_size(), status.error_message());
    return;
  }
  for (const auto& point : request.points()) {
    auto& sample = samples.values.at(point.tag());
    sample.publishedFlags = sample.flags;
    sample.qualityChanged = false;
  }
  LOG_INFO("ModbusRTU 停止时已标记最近采样为非当前: conn_name={}, 点数={}",
           connName, request.points_size());
}

bool LinkManager::publishSampleLocked(const std::string& connName, uint32_t connId, const std::string& tag,
                                      PollSample& sample, const DataCenterProto::AgcPowerFeedback* feedback) {
  auto request = makeSampleUpdate(connId, tag, sample);
  if (feedback) *request.mutable_agc_feedback() = *feedback;
  const auto status = dataCenter_.PublishSample(request);
  if (!status.ok()) {
    updateLastError(connName, status.error_message());
    LOG_ERROR("ModbusRTU 发布采集值失败: conn_name={}, tag={}, 品质位=0x{:02X}, 原因={}",
              connName, tag, sample.flags, status.error_message());
    return false;
  }
  if (feedback) {
    LOG_DEBUG("ModbusRTU 已发布写后有功实测: conn_name={}, tag={}, token={}, 事务序号={}, 采样时间={}",
              connName, tag, feedback->token(), sample.transactionOrder, sample.tsMs);
  }
  if (sample.publishedFlags != sample.flags) {
    LOG_DEBUG("ModbusRTU 已发布采集品质变化: conn_name={}, tag={}, 品质位=0x{:02X}, 采样时间={}",
              connName, tag, sample.flags, sample.tsMs);
  }
  sample.publishedFlags = sample.flags;
  sample.qualityChanged = false;
  if (sample.flags == 0) {
    if (const auto* numeric = std::get_if<Decimal20>(&sample.value)) sample.publishedNumeric = *numeric;
  }
  return true;
}

bool LinkManager::acceptSample(const std::string& connName, uint32_t connId, PollSamples& samples,
                               const std::string& tag, PollSample::Value value, const Decimal20& deadband,
                               int64_t tsMs, uint64_t order, std::stop_token stopToken, SampleOrigin origin) {
  std::lock_guard lock(samples.mu);
  if (stopToken.stop_requested()) return false;
  auto& sample = samples.values[tag];
  // 先返回的抄读可能稍晚完成换算，不能让它倒灌到已发布的新样本。
  if (order && order <= sample.transactionOrder) return false;
  sample.transactionOrder = order;
  sample.qualityChanged |= sample.flags != 0;
  sample.flags = 0;
  sample.tsMs = tsMs;
  sample.value = std::move(value);
  const auto* numeric = std::get_if<Decimal20>(&sample.value);
  if (numeric) samples.missedPowerRounds.erase(tag);
  if (origin == SampleOrigin::UnconfirmedWrite) {
    // 只刷新实测及源时标，绕过普通死区，绝不借用其他写入的反馈标识。
    return publishSampleLocked(connName, connId, tag, sample, nullptr);
  }
  const bool priorityRead = origin == SampleOrigin::ConfirmedWrite;
  const bool filtered = !sample.qualityChanged && sample.publishedFlags == 0 &&
                        numeric && sample.publishedNumeric &&
                        !mskdsp::numeric::ShouldReport(*numeric, *sample.publishedNumeric, deadband);
  FeedbackWindow* matched = nullptr;
  if (auto it = samples.feedbackByTag.find(tag); it != samples.feedbackByTag.end()) {
    auto& window = it->second;
    const auto* lastWriteOrder = samples.writeOrder(window.writeTag);
    if (std::chrono::steady_clock::now() >= window.expires || window.superseded.stop_requested() ||
        !lastWriteOrder || lastWriteOrder->load() != window.writeOrder) {
      samples.feedbackByTag.erase(it);
    } else if (order > window.writeOrder && numeric && (!filtered || priorityRead || window.remainingPolls > 0)) {
      matched = &window;
      // 正常上报的爬坡量测不占额外名额，稳定后仍能采到同值确认。
      if (filtered && !priorityRead) --window.remainingPolls;
    }
  }
  if (!matched && filtered) {
    LOG_DEBUG("ModbusRTU 死区过滤上报: conn_name={}, tag={}, 当前值={}, 上次值={}, 死区={}",
              connName, tag, numeric->ToString(), sample.publishedNumeric->ToString(), deadband.ToString());
    return false;
  }
  const bool published = publishSampleLocked(connName, connId, tag, sample, matched ? &matched->feedback : nullptr);
  if (!matched) return published;
  // 只有首笔优先读实际返回后才清除它的撤销标记。
  if (priorityRead) matched->firstRead = std::stop_source{std::nostopstate};
  const bool firstPending = matched->firstRead.stop_possible() && !matched->firstRead.stop_requested();
  const bool morePending = matched->followUps.stop_possible() && !matched->followUps.stop_requested();
  if (!firstPending && !morePending) return published;
  // 普通轮询可能早于排队的首读到位。只撤销本次写入尚未提交的读，保留关联窗口。
  if (!published) {
    matched->lastReportedPower.reset();
  } else if (matched->readTarget && matched->readTarget->Reached(*numeric)) {
    if (firstPending) matched->firstRead.request_stop();
    matched->followUps.request_stop();
    LOG_INFO("ModbusRTU 关联实测到位，停止优先回读: conn_name={}, tag={}, token={}, 目标_kw={}, 优先读={}",
             connName, tag, matched->feedback.token(), matched->readTarget->targetKw.ToString(), priorityRead);
  } else if (morePending && matched->lastReportedPower && *matched->lastReportedPower == *numeric) {
    matched->followUps.request_stop();
    LOG_INFO("ModbusRTU 两次关联实测相同，停止补读，未确认到位: conn_name={}, tag={}, token={}, 实测={}",
             connName, tag, matched->feedback.token(), numeric->ToString());
  } else {
    matched->lastReportedPower = *numeric;
  }
  return published;
}

void LinkManager::readPowerFeedback(const std::string& connName, const ModbusRTUProto::LinkConfig& config,
                                    const PendingWriteCommand& command, Bus& bus, PollSamples& samples,
                                    FeedbackWindow window, std::stop_token stopToken) {
  const auto& read = *command.powerRead;
  const auto& dispatch = command.update.agc_dispatch();
  const auto deadline = window.expires;
  const auto ack = window.acknowledgedAt;
  const auto writeOrder = window.writeOrder;
  auto* lastWriteOrder = samples.writeOrder(command.update.dst_tag());
  if (!lastWriteOrder || lastWriteOrder->load() != writeOrder) return;
  // 复用原写线程，一条连接最多挂一笔额外读。停止或更新目标均能撤销未提交的读。
  std::stop_source cancel;
  const auto withdraw = [&cancel] { cancel.request_stop(); };
  std::stop_callback stopping(stopToken, withdraw);
  std::stop_callback replacing(command.superseded.get_token(), withdraw);
  // 同连接的后续写也要优先于尚未提交的首读，包括手动写和不能合并的增量。
  std::stop_callback pendingWrite(command.followUps.get_token(), withdraw);
  if (ack) {
    window.feedback.set_token(dispatch.token());
    window.feedback.set_group_conn_id(command.update.src_conn_id());
    window.feedback.set_measurement_tag(dispatch.measurement_tag());
    window.feedback.set_route_revision(dispatch.route_revision());
    window.writeTag = command.update.dst_tag();
    window.superseded = command.superseded.get_token();
    window.firstRead = cancel;
    window.followUps = command.followUps;
    window.readTarget = PowerReadTarget::Resolve(dispatch, window.feedback);
    if (window.feedback.has_write_grid()) {
      const auto& grid = window.feedback.write_grid();
      LOG_DEBUG("ModbusRTU 有功写点参数: conn_name={}, tag={}, token={}, 设点={}, 步长={}, 可上调步数={}, 可下调步数={}",
                connName, window.writeTag, dispatch.token(), grid.setpoint_decimal(), grid.step_decimal(),
                grid.increase_steps(), grid.decrease_steps());
    }
  }
  size_t limit = kMaxPowerReads;
  {
    std::lock_guard lock(samples.mu);
    if (cancel.stop_requested() || !writeOrder || lastWriteOrder->load() != writeOrder ||
        std::chrono::steady_clock::now() >= deadline) return;
    // 未确认写仅做本轮优先采集，后续普通轮询也不能沿用旧窗口。
    if (ack) {
      samples.feedbackByTag.insert_or_assign(read.point.tag, std::move(window));
    } else {
      samples.feedbackByTag.erase(read.point.tag);
    }
    const auto misses = samples.missedPowerRounds.find(read.point.tag);
    if (misses != samples.missedPowerRounds.end() && misses->second >= kMissingPowerRoundLimit) limit = 1;
  }
  const auto firstStage = ack ? AgcReadStage::ConfirmedFirst : AgcReadStage::UnconfirmedFirst;
  const auto origin = ack ? SampleOrigin::ConfirmedWrite : SampleOrigin::UnconfirmedWrite;
  bool updated = false;
  bool allReadsFailed = true;
  for (size_t i = 0; i < limit; ++i) {
    const auto token = i == 0 ? cancel.get_token() : command.followUps.get_token();
    if (cancel.stop_requested() || token.stop_requested() || lastWriteOrder->load() != writeOrder ||
        std::chrono::steady_clock::now() >= deadline) return;
    PollOrder order;
    BusTarget target{static_cast<uint8_t>(config.device_id()), connName, token, BusPriority::AgcFeedback};
    // 入队前登记阶段，所有首读优先于缺测重读，已有新实测的设备最后补读。
    target.readStage = i == 0 ? firstStage : (updated ? AgcReadStage::FollowUp : AgcReadStage::MissingRetry);
    if (command.task) command.task->beginFeedback(target.readStage);
    target.transactionOrder = &order.submitted;
    target.precedingOrder = &order.preceding;
    target.lastWriteOrder = lastWriteOrder;
    target.expectedWriteOrder = writeOrder;
    target.deadline = deadline;
    Decimal20 value;
    bool decodeFailed = false;
    const auto status = readNumericRegister(bus, target, read.point, read.start, read.quantity, read.offset,
                                            &value, decodeFailed);
    const auto tsMs = sampleTimeMs();
    if (cancel.stop_requested() || lastWriteOrder->load() != writeOrder || token.stop_requested() ||
        std::chrono::steady_clock::now() >= deadline) return;
    if (!status.ok()) {
      // 优先读不改变整轮采集品质，也不允许用失败前后的两个相同值提前结束观察。
      LOG_WARNING("ModbusRTU 写后有功回读失败: conn_name={}, tag={}, token={}, 第{}次, 原因={}, 阶段={}, 写已确认={}",
                  connName, read.point.tag, dispatch.token(), i + 1, status.error_message(),
                  agcReadStageName(target.readStage), ack.has_value());
      if (!order.submitted) allReadsFailed = false;
      if (!ack) continue;
      std::lock_guard lock(samples.mu);
      const auto it = samples.feedbackByTag.find(read.point.tag);
      const auto sample = samples.values.find(read.point.tag);
      if (it != samples.feedbackByTag.end() && it->second.writeOrder == writeOrder &&
          (sample == samples.values.end() || !order.supersededBy(sample->second.transactionOrder))) {
        if (i == 0) it->second.firstRead = std::stop_source{std::nostopstate};
        it->second.lastReportedPower.reset();
      }
      continue;
    }
    allReadsFailed = false;
    if (ack) {
      const auto finished = std::chrono::steady_clock::now();
      LOG_INFO("ModbusRTU 写后有功回读完成: conn_name={}, tag={}, token={}, 写序号={}, 读序号={}, 实测={}, 写应答至回读={}毫秒, 第{}次, 收到设点至回读={}毫秒",
               connName, read.point.tag, dispatch.token(), writeOrder, order.submitted, value.ToString(),
               std::chrono::duration_cast<std::chrono::milliseconds>(finished - *ack).count(), i + 1,
               std::chrono::duration_cast<std::chrono::milliseconds>(finished - command.received).count());
    }
    const bool published = acceptSample(connName, command.update.dst_conn_id(), samples, read.point.tag, value,
                                        read.point.deadband, tsMs, order.submitted, token, origin);
    if (published && !updated) {
      updated = true;
      const auto elapsed = std::chrono::steady_clock::now() - command.received;
      LOG_INFO("ModbusRTU 本轮首次有功实测已上送: conn_name={}, tag={}, token={}, 写已确认={}, 读序号={}, 实测={}, 阶段={}, 收到设点至上送={}毫秒",
               connName, read.point.tag, dispatch.token(), ack.has_value(), order.submitted, value.ToString(),
               agcReadStageName(target.readStage), std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
      if (!ack) return;
    }
  }
  if (cancel.stop_requested() || command.followUps.stop_requested() || lastWriteOrder->load() != writeOrder) return;
  if (allReadsFailed) {
    std::lock_guard lock(samples.mu);
    auto& misses = samples.missedPowerRounds[read.point.tag];
    if (misses < kMissingPowerRoundLimit) ++misses;
    LOG_WARNING("ModbusRTU 本轮有功实测全部读取失败: conn_name={}, tag={}, token={}, 次数={}, 下轮限制单读={}",
                connName, read.point.tag, dispatch.token(), limit, misses >= kMissingPowerRoundLimit);
  } else if (!updated) {
    LOG_WARNING("ModbusRTU 本轮未上送新有功实测: conn_name={}, tag={}, token={}, 次数={}",
                connName, read.point.tag, dispatch.token(), limit);
  } else {
    LOG_INFO("ModbusRTU 优先回读次数用尽，未确认到位: conn_name={}, tag={}, token={}, 次数={}",
             connName, read.point.tag, dispatch.token(), limit);
  }
}

void LinkManager::pollLoop(std::string connName,
                           uint32_t connId, uint64_t communicationGeneration,
                           ModbusRTUProto::LinkConfig config,
                           PointTable pointTable,
                           std::shared_ptr<Bus> bus, PollSamples& samples,
                           std::stop_token stopToken) {
  setCommunicationState(connName, communicationGeneration, CommunicationState::Unknown);
  PollOrder order;
  BusTarget target{static_cast<uint8_t>(config.device_id()), connName, stopToken};
  target.transactionOrder = &order.submitted;
  target.precedingOrder = &order.preceding;
  const auto interval = std::chrono::milliseconds(config.poll_interval_ms());
  std::mutex intervalMutex;
  std::condition_variable_any intervalCv;
  const auto waitForNextRound = [&] {
    std::unique_lock lock(intervalMutex);
    (void)intervalCv.wait_for(lock, stopToken, interval, [] { return false; });
  };
  const auto points = pointTable.Points();
  const auto acceptPoll = [&](const std::string& tag, PollSample::Value value,
                              const Decimal20& deadband, int64_t tsMs) {
    acceptSample(connName, connId, samples, tag, std::move(value), deadband, tsMs, order.submitted, stopToken,
                 SampleOrigin::Poll);
  };
  const auto rejectSample = [&](const std::string& tag, uint32_t flags, PollOrder failedOrder) {
    std::lock_guard lock(samples.mu);
    if (stopToken.stop_requested()) return;
    auto it = samples.values.find(tag);
    if (it == samples.values.end()) return;
    auto& sample = it->second;
    if (failedOrder.supersededBy(sample.transactionOrder)) return;
    if (auto window = samples.feedbackByTag.find(tag); window != samples.feedbackByTag.end()) {
      window->second.lastReportedPower.reset();
    }
    if (failedOrder.submitted) sample.transactionOrder = failedOrder.submitted;
    sample.qualityChanged |= sample.flags != flags;
    sample.flags = flags;
    if (sample.qualityChanged || sample.publishedFlags != flags) {
      publishSampleLocked(connName, connId, tag, sample, nullptr);
    }
  };
  const auto readPlanMode = config.has_read_plan() ? config.read_plan().mode() : ModbusRTUProto::READ_PLAN_MODE_POINT;
  const bool useExplicitPlan = (readPlanMode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT &&
                                config.read_plan().blocks_size() > 0);
  if (useExplicitPlan) {
    LOG_INFO("ModbusRTU 轮询使用显式抄读方案: conn_name={}, blocks={}, interval={}ms",
             connName,
             config.read_plan().blocks_size(),
             config.poll_interval_ms());
  }
  LOG_INFO("ModbusRTU 轮询开始: conn_name={}, points={}, interval={}ms", connName, points.size(), config.poll_interval_ms());

  if (!useExplicitPlan) {
    while (!stopToken.stop_requested()) {
      uint64_t pollingErrorRevision = 0;
      size_t roundSuccessCount = 0;
      {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = linksByName_.find(connName);
        if (it != linksByName_.end()) {
          pollingErrorRevision = it->second.pollingErrorRevision;
        }
      }
      for (const auto& point : points) {
        if (stopToken.stop_requested()) {
          break;
        }
        if (isWriteFunction(point.function)) {
          continue;
        }

        uint32_t address = point.address;
        if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
          if (address == 0) {
            rejectSample(point.tag, kSampleInvalid, {});
            updateLastError(connName, "address_base=ONE 但 address 为 0");
            LOG_WARNING("ModbusRTU 点表地址非法: conn_name={}, tag={}, address=0", connName, point.tag);
            continue;
          }
          address -= 1;
        }

        grpc::Status status;
        bool pointDecodeFailed = false;
        if (point.function == ModbusRTUProto::FUNCTION_READ_COILS) {
          bool value = false;
          status = bus->ReadCoil(target, static_cast<uint16_t>(address), &value);
          if (status.ok()) {
            roundSuccessCount += 1;
            acceptPoll(point.tag, value, point.deadband, sampleTimeMs());
          }
        } else if (point.function == ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS ||
                   point.function == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS) {
          const bool isInputRegisters = point.function == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS;
          std::optional<Decimal20> engValue;
          if (isRegisterBoolPoint(point)) {
            uint32_t raw = 0;
            if (point.regCount == 1) {
              uint16_t value = 0;
              status = isInputRegisters
                  ? bus->ReadInputRegister(target,
                                           static_cast<uint16_t>(address),
                                           &value)
                  : bus->ReadHoldingRegister(target,
                                             static_cast<uint16_t>(address),
                                             &value);
              if (status.ok()) {
                if (point.byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
                  value = swapWordBytes(value);
                }
                raw = value;
              }
            } else if (point.regCount == 2) {
              std::vector<uint16_t> values;
              status = isInputRegisters
                  ? bus->ReadInputRegisters(target,
                                            static_cast<uint16_t>(address),
                                            2,
                                            &values)
                  : bus->ReadHoldingRegisters(target,
                                              static_cast<uint16_t>(address),
                                              2,
                                              &values);
              if (status.ok()) {
                if (values.size() != 2) {
                  status = grpc::Status(grpc::StatusCode::UNAVAILABLE,
                                        isInputRegisters ? "输入寄存器响应数量异常" : "保持寄存器响应数量异常");
                } else {
                  raw = decodeUint32(values[0], values[1], point.wordOrder, point.byteOrder);
                }
              }
            } else {
              pointDecodeFailed = true;
              status = grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "寄存器 BOOL 点位 reg_count 不支持");
            }
            if (status.ok()) {
              const bool bitValue = DecodeRegisterBool(raw, point.bitIndex, point.enumValue);
              LOG_DEBUG("ModbusRTU 读取寄存器遥信: conn_name={}, tag={}, raw={}, bit_index={}, enum_value={}, value={}",
                        connName,
                        point.tag,
                        raw,
                        point.bitIndex.has_value() ? std::to_string(point.bitIndex.value()) : "-",
                        point.enumValue.has_value() ? std::to_string(point.enumValue.value()) : "-",
                        bitValue);
              // 现场帧已成功接收并解析，通信健康不依赖 DataCenter 上报结果。
              roundSuccessCount += 1;
              acceptPoll(point.tag, bitValue, point.deadband, sampleTimeMs());
            }
          } else {
            engValue.emplace();
            status = readNumericRegister(*bus, target, point, static_cast<uint16_t>(address),
                                         static_cast<uint16_t>(point.regCount), 0, &*engValue, pointDecodeFailed);
          }
          if (status.ok() && engValue.has_value()) {
            // 工程量换算成功即视为有效抄读，死区过滤不影响通信健康统计。
            roundSuccessCount += 1;
            acceptPoll(point.tag, *engValue, point.deadband, sampleTimeMs());
          }
        } else {
          pointDecodeFailed = true;
          status = grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "不支持的功能码");
        }

        // 撤销排队中的读或丢弃停止后才返回的结果，不产生采集故障。
        if (stopToken.stop_requested()) break;
        if (!status.ok()) {
          rejectSample(point.tag, pointDecodeFailed ? kSampleInvalid : readFailureFlags(status), order);
          updateLastError(connName, status.error_message());
          LOG_WARNING("ModbusRTU 轮询点失败: conn_name={}, tag={}, 原因={}", connName, point.tag, status.error_message());
        }
      }

      if (stopToken.stop_requested()) {
        break;
      }
      bool cycleSucceeded = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = linksByName_.find(connName);
        cycleSucceeded = it != linksByName_.end() && it->second.pollingErrorRevision == pollingErrorRevision;
      }
      if (cycleSucceeded) {
        clearLastError(connName, LastErrorSource::kPolling);
      }
      setCommunicationState(
          connName, communicationGeneration,
          roundSuccessCount > 0 ? CommunicationState::Healthy : CommunicationState::Unhealthy);
      waitForNextRound();
    }

    LOG_INFO("ModbusRTU 轮询结束: conn_name={}", connName);
    return;
  }

  struct NormalizedPoint {
    std::string tag;
    ModbusRTUProto::FunctionCode function = ModbusRTUProto::FUNCTION_UNSPECIFIED;
    ModbusRTUProto::DataType type = ModbusRTUProto::DATA_TYPE_UNSPECIFIED;
    uint32_t address = 0;
    uint32_t regCount = 1;
    ModbusRTUProto::WordOrder wordOrder = ModbusRTUProto::WORD_ORDER_HL;
    ModbusRTUProto::ByteOrder byteOrder = ModbusRTUProto::BYTE_ORDER_AB;
    Decimal20 scale = Decimal20::FromInt64(1).value();
    Decimal20 offset;
    Decimal20 deadband;
    std::optional<uint32_t> bitIndex;
    std::optional<uint32_t> enumValue;
  };

  std::vector<NormalizedPoint> registerPoints;
  std::vector<NormalizedPoint> coilPoints;
  registerPoints.reserve(points.size());
  coilPoints.reserve(points.size());

  for (const auto& point : points) {
    uint32_t address = point.address;
    if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
      if (address == 0) {
        updateLastError(connName, "address_base=ONE 但 address 为 0");
        LOG_WARNING("ModbusRTU 点表地址非法: conn_name={}, tag={}, address=0", connName, point.tag);
        continue;
      }
      address -= 1;
    }

    NormalizedPoint normalized;
    normalized.tag = point.tag;
    normalized.function = point.function;
    normalized.type = point.type;
    normalized.address = address;
    normalized.regCount = point.regCount;
    normalized.wordOrder = point.wordOrder;
    normalized.byteOrder = point.byteOrder;
    normalized.scale = point.scale;
    normalized.offset = point.offset;
    normalized.deadband = point.deadband;
    normalized.bitIndex = point.bitIndex;
    normalized.enumValue = point.enumValue;

    if (isReadRegisterFunction(point.function)) {
      registerPoints.push_back(std::move(normalized));
    } else if (point.function == ModbusRTUProto::FUNCTION_READ_COILS) {
      coilPoints.push_back(std::move(normalized));
    } else if (!isWriteFunction(point.function)) {
      LOG_WARNING("ModbusRTU 点表功能码不支持: conn_name={}, tag={}, function={}",
                  connName,
                  point.tag,
                  static_cast<int>(point.function));
    }
  }

  if (!registerPoints.empty()) {
    size_t uncoveredCount = 0;
    std::vector<std::string> sampleTags;
    sampleTags.reserve(5);
    for (const auto& point : registerPoints) {
      bool covered = false;
      for (const auto& block : config.read_plan().blocks()) {
        if (block.function() != point.function) {
          continue;
        }
        uint32_t start = block.start();
        if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
          if (start == 0) {
            continue;
          }
          start -= 1;
        }
        const uint32_t end = start + block.quantity() - 1;
        if (point.address >= start && (point.address + point.regCount - 1) <= end) {
          covered = true;
          break;
        }
      }
      if (!covered) {
        uncoveredCount += 1;
        if (sampleTags.size() < 5) {
          sampleTags.push_back(point.tag);
        }
      }
    }
    if (uncoveredCount > 0) {
      std::string sample;
      for (size_t i = 0; i < sampleTags.size(); ++i) {
        if (i > 0) {
          sample.append(",");
        }
        sample.append(sampleTags[i]);
      }
      LOG_WARNING("ModbusRTU 显式抄读区间未覆盖点表: conn_name={}, 未覆盖点数={}, 示例={}",
                  connName,
                  uncoveredCount,
                  sample);
    }
  }

  while (!stopToken.stop_requested()) {
    uint64_t pollingErrorRevision = 0;
    size_t roundSuccessCount = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      if (it != linksByName_.end()) {
        pollingErrorRevision = it->second.pollingErrorRevision;
      }
    }
    // 本轮同一标签有成功样本时，优先使用它，避免重叠区间误发坏品质。
    std::unordered_set<std::string> successfulTags;
    // 区间失败延后到轮末处理，必须保留实际失败事务的序号。
    struct PollFailure {
      uint32_t flags = 0;
      PollOrder order;
    };
    std::unordered_map<std::string, PollFailure> failures;
    const auto markFailed = [&](const std::string& tag, uint32_t flags) {
      auto& failure = failures[tag];
      failure.flags |= flags;
      failure.order = order;
    };
    successfulTags.reserve(registerPoints.size());

    for (const auto& block : config.read_plan().blocks()) {
      if (stopToken.stop_requested()) {
        break;
      }
      if (block.function() != ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS &&
          block.function() != ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS) {
        updateLastError(connName, "显式抄读区间功能码不支持");
        LOG_WARNING("ModbusRTU 显式抄读区间功能码不支持: conn_name={}, function={}",
                    connName,
                    static_cast<int>(block.function()));
        continue;
      }
      const bool isInputRegisters = block.function() == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS;
      const auto registerName = isInputRegisters ? "输入寄存器" : "保持寄存器";
      if (block.quantity() == 0) {
        updateLastError(connName, "read_plan.blocks.quantity 不能为空");
        LOG_WARNING("ModbusRTU 显式抄读区间数量非法: conn_name={}, quantity=0", connName);
        continue;
      }
      uint32_t start = block.start();
      if (config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE) {
        if (start == 0) {
          updateLastError(connName, "read_plan.blocks.start 不能为 0（address_base=ONE）");
          LOG_WARNING("ModbusRTU 显式抄读区间起始地址非法: conn_name={}, start=0", connName);
          continue;
        }
        start -= 1;
      }

      const uint32_t end = start + block.quantity() - 1;
      const auto isCovered = [&](const NormalizedPoint& point) {
        return point.function == block.function() && point.address >= start &&
               (point.address + point.regCount - 1) <= end;
      };
      const auto markBlockFailed = [&](uint32_t flags) {
        for (const auto& point : registerPoints) {
          if (isCovered(point)) markFailed(point.tag, flags);
        }
      };
      LOG_DEBUG("ModbusRTU 轮询区间抄读: conn_name={}, start={}, quantity={}",
                connName,
                start,
                block.quantity());

      std::vector<uint16_t> values;
      auto status = isInputRegisters
          ? bus->ReadInputRegisters(target,
                                    static_cast<uint16_t>(start),
                                    static_cast<uint16_t>(block.quantity()),
                                    &values)
          : bus->ReadHoldingRegisters(target,
                                      static_cast<uint16_t>(start),
                                      static_cast<uint16_t>(block.quantity()),
                                      &values);
      if (stopToken.stop_requested()) break;
      if (!status.ok()) {
        markBlockFailed(readFailureFlags(status));
        updateLastError(connName, status.error_message());
        LOG_WARNING("ModbusRTU 轮询区间抄读失败: conn_name={}, start={}, quantity={}, 原因={}",
                    connName,
                    start,
                    block.quantity(),
                    status.error_message());
        continue;
      }
      if (values.size() != block.quantity()) {
        markBlockFailed(kSampleNotTopical);
        updateLastError(connName, std::string(registerName) + "响应数量异常");
        LOG_WARNING("ModbusRTU 轮询区间响应数量异常: conn_name={}, start={}, quantity={}, 实际={}",
                    connName,
                    start,
                    block.quantity(),
                    values.size());
        continue;
      }

      const auto tsMs = sampleTimeMs();
      size_t matchedPoints = 0;
      for (const auto& point : registerPoints) {
        if (!isCovered(point)) {
          continue;
        }
        if (successfulTags.contains(point.tag)) {
          LOG_WARNING("ModbusRTU 显式抄读区间重叠: conn_name={}, tag={} 已被重复抄读",
                      connName,
                      point.tag);
          continue;
        }
        const size_t offset = static_cast<size_t>(point.address - start);
        Decimal20 engValue;
        if (point.type == ModbusRTUProto::DATA_TYPE_BOOL &&
            (point.bitIndex.has_value() || point.enumValue.has_value())) {
          uint32_t raw = 0;
          if (point.regCount == 1) {
            if (offset >= values.size()) {
              markFailed(point.tag, kSampleInvalid);
              updateLastError(connName, std::string(registerName) + "地址溢出");
              LOG_WARNING("ModbusRTU 轮询区间解码越界: conn_name={}, tag={}, offset={}",
                          connName,
                          point.tag,
                          offset);
              continue;
            }
            uint16_t value = values[offset];
            if (point.byteOrder == ModbusRTUProto::BYTE_ORDER_BA) {
              value = swapWordBytes(value);
            }
            raw = value;
          } else if (point.regCount == 2) {
            if (offset + 1 >= values.size()) {
              markFailed(point.tag, kSampleInvalid);
              updateLastError(connName, std::string(registerName) + "地址溢出");
              LOG_WARNING("ModbusRTU 轮询区间解码越界: conn_name={}, tag={}, offset={}",
                          connName,
                          point.tag,
                          offset);
              continue;
            }
            raw = decodeUint32(values[offset], values[offset + 1], point.wordOrder, point.byteOrder);
          } else {
            markFailed(point.tag, kSampleInvalid);
            updateLastError(connName, "寄存器 BOOL 点位 reg_count 不支持");
            LOG_WARNING("ModbusRTU 轮询区间寄存器BOOL点位 reg_count 不支持: conn_name={}, tag={}", connName, point.tag);
            continue;
          }
          const bool bitValue = DecodeRegisterBool(raw, point.bitIndex, point.enumValue);
          LOG_DEBUG("ModbusRTU 读取寄存器遥信: conn_name={}, tag={}, raw={}, bit_index={}, enum_value={}, value={}",
                    connName,
                    point.tag,
                    raw,
                    point.bitIndex.has_value() ? std::to_string(point.bitIndex.value()) : "-",
                    point.enumValue.has_value() ? std::to_string(point.enumValue.value()) : "-",
                    bitValue);
          acceptPoll(point.tag, bitValue, point.deadband, tsMs);
        } else {
          status = decodeNumericRegister(connName, point, values, offset, &engValue);
          if (!status.ok()) {
            markFailed(point.tag, kSampleInvalid);
            updateLastError(connName, status.error_message());
            LOG_WARNING("ModbusRTU 轮询区间数值解码失败: conn_name={}, tag={}, 原因={}",
                        connName, point.tag, status.error_message());
            continue;
          }
          acceptPoll(point.tag, engValue, point.deadband, tsMs);
        }
        successfulTags.insert(point.tag);
        ++matchedPoints;
        ++roundSuccessCount;
      }

      if (matchedPoints == 0) {
        LOG_DEBUG("ModbusRTU 轮询区间未命中点表: conn_name={}, start={}, quantity={}",
                  connName,
                  start,
                  block.quantity());
      }
    }

    for (const auto& [tag, failure] : failures) {
      if (!successfulTags.contains(tag)) rejectSample(tag, failure.flags, failure.order);
    }

    for (const auto& point : coilPoints) {
      if (stopToken.stop_requested()) {
        break;
      }
      bool value = false;
      auto status = bus->ReadCoil(target,
                                  static_cast<uint16_t>(point.address),
                                  &value);
      if (stopToken.stop_requested()) break;
      if (status.ok()) {
        roundSuccessCount += 1;
        acceptPoll(point.tag, value, point.deadband, sampleTimeMs());
      } else {
        rejectSample(point.tag, readFailureFlags(status), order);
        updateLastError(connName, status.error_message());
        LOG_WARNING("ModbusRTU 轮询点失败: conn_name={}, tag={}, 原因={}", connName, point.tag, status.error_message());
      }
    }

    if (stopToken.stop_requested()) {
      break;
    }
    bool cycleSucceeded = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = linksByName_.find(connName);
      cycleSucceeded = it != linksByName_.end() && it->second.pollingErrorRevision == pollingErrorRevision;
    }
    if (cycleSucceeded) {
      clearLastError(connName, LastErrorSource::kPolling);
    }
    setCommunicationState(
        connName, communicationGeneration,
        roundSuccessCount > 0 ? CommunicationState::Healthy : CommunicationState::Unhealthy);
    waitForNextRound();
  }

  LOG_INFO("ModbusRTU 轮询结束: conn_name={}", connName);
}

void LinkManager::setLastErrorLocked(LinkRuntime* link,
                                      const std::string& error,
                                      LastErrorSource source) {
  if (link == nullptr) {
    return;
  }
  switch (source) {
    case LastErrorSource::kPolling:
      link->pollingError = error;
      link->pollingErrorRevision += 1;
      break;
    case LastErrorSource::kCommand:
      link->commandError = error;
      break;
    case LastErrorSource::kSubscription:
      link->subscriptionError = error;
      break;
    case LastErrorSource::kLifecycle:
      link->lifecycleError = error;
      break;
    case LastErrorSource::kNone:
      return;
  }

  if (!link->lifecycleError.empty()) {
    link->lastError = link->lifecycleError;
  } else if (!link->subscriptionError.empty()) {
    link->lastError = link->subscriptionError;
  } else if (!link->commandError.empty()) {
    link->lastError = link->commandError;
  } else {
    link->lastError = link->pollingError;
  }
}

void LinkManager::clearLastErrorLocked(LinkRuntime* link, LastErrorSource source) {
  if (link == nullptr) {
    return;
  }
  switch (source) {
    case LastErrorSource::kPolling:
      link->pollingError.clear();
      break;
    case LastErrorSource::kCommand:
      link->commandError.clear();
      break;
    case LastErrorSource::kSubscription:
      link->subscriptionError.clear();
      break;
    case LastErrorSource::kLifecycle:
      link->lifecycleError.clear();
      break;
    case LastErrorSource::kNone:
      return;
  }

  if (!link->lifecycleError.empty()) {
    link->lastError = link->lifecycleError;
  } else if (!link->subscriptionError.empty()) {
    link->lastError = link->subscriptionError;
  } else if (!link->commandError.empty()) {
    link->lastError = link->commandError;
  } else {
    link->lastError = link->pollingError;
  }
}

void LinkManager::updateLastError(const std::string& connName,
                                   const std::string& error,
                                   LastErrorSource source) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return;
  }
  setLastErrorLocked(&it->second, error, source);
}

void LinkManager::clearLastError(const std::string& connName, LastErrorSource source) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = linksByName_.find(connName);
  if (it == linksByName_.end()) {
    return;
  }
  std::string previous;
  switch (source) {
    case LastErrorSource::kPolling:
      previous = it->second.pollingError;
      break;
    case LastErrorSource::kCommand:
      previous = it->second.commandError;
      break;
    case LastErrorSource::kSubscription:
      previous = it->second.subscriptionError;
      break;
    case LastErrorSource::kLifecycle:
      previous = it->second.lifecycleError;
      break;
    case LastErrorSource::kNone:
      break;
  }
  clearLastErrorLocked(&it->second, source);
  if (!previous.empty()) {
    LOG_INFO("ModbusRTU 错误已恢复: conn_name={}, 错误来源={}, 原因={}",
             connName,
             source == LastErrorSource::kPolling ? "轮询" :
                 source == LastErrorSource::kCommand ? "写命令" :
                 source == LastErrorSource::kSubscription ? "命令订阅" : "生命周期",
             previous);
  }
}

}  // namespace ModbusRTU
