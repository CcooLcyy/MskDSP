#include "ModbusRTUSerialBus.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <format>
#include <sys/ioctl.h>
#include <utility>
#include <vector>

#include <boost/asio/read.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include "Logger.h"

namespace ModbusRTU {
namespace {
constexpr uint8_t kFunctionReadCoils = 0x01;
constexpr uint8_t kFunctionReadHoldingRegisters = 0x03;
constexpr uint8_t kFunctionReadInputRegisters = 0x04;
constexpr uint8_t kFunctionWriteSingleCoil = 0x05;
constexpr uint8_t kFunctionWriteSingleRegister = 0x06;
constexpr uint8_t kFunctionWriteMultipleRegisters = 0x10;
constexpr char kHexDigits[] = "0123456789ABCDEF";
constexpr size_t kMaxConsecutiveTimeouts = 3;
constexpr size_t kMaxWriteMultipleRegistersQuantity = 123;

std::string bytesToHex(const std::vector<uint8_t> &data) {
  if (data.empty()) {
    return {};
  }
  std::string out;
  out.reserve(data.size() * 3 - 1);
  for (size_t i = 0; i < data.size(); ++i) {
    const auto byte = data[i];
    out.push_back(kHexDigits[(byte >> 4) & 0x0F]);
    out.push_back(kHexDigits[byte & 0x0F]);
    if (i + 1 != data.size()) {
      out.push_back(' ');
    }
  }
  return out;
}
}  // namespace

SerialBus::SerialBus(ModbusRTUProto::SerialConfig config, SerialActivity activity) :
  ScheduledBus(std::format("直连, device={}", config.device())),
  config_(std::move(config)),
  port_(io_),
  activity_(std::move(activity)) {}

SerialBus::~SerialBus() {
  Close();
}

const ModbusRTUProto::SerialConfig& SerialBus::config() const {
  return config_;
}

void SerialBus::closeTransportLocked() {
  // 连续超时可能已重置串口，仍需在总线真正关闭时释放灯位。
  if (activityOpen_) {
    activity_(SerialEvent::Closed);
    activityOpen_ = false;
  }
  if (!opened_) {
    return;
  }
  boost::system::error_code ec;
  port_.close(ec);
  if (ec) {
    LOG_WARNING("ModbusRTU 串口关闭失败: device={}, 原因={}", config_.device(), ec.message());
  } else {
    LOG_INFO("ModbusRTU 串口已关闭: device={}", config_.device());
  }
}

template <typename ReadResponse>
grpc::Status SerialBus::exchange(BusTarget target, const std::vector<uint8_t>& frame, ReadResponse readResponse) {
  Transaction transaction(*this);
  auto status = transaction.acquire(target, frame[1]);
  if (!status.ok()) return status;

  // 事务独占物理串口直到应答校验和错误恢复结束，期间其他连接可以排队、撤销或复用已打开的串口。
  status = waitForIdleLocked();
  if (!status.ok()) return status;
  status = transaction.commit(target);
  if (!status.ok()) return status;

  boost::system::error_code ec;
  const auto written = boost::asio::write(port_, boost::asio::buffer(frame), ec);
  // 从写入驱动的时刻再预留整段报文的线上发送时间，覆盖低速口和部分写入。
  const auto txEnd = Clock::now() + characterTime(static_cast<double>(written));
  if (ec) {
    status = grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("串口写入失败: {}", ec.message()));
  } else {
    if (activity_) {
      activity_(SerialEvent::Tx);
    }
    const auto timeoutMs = target.responseTimeoutMs(config_.read_timeout_ms());
    LOG_INFO("ModbusRTU 报文发送: 设备={}, 长度={}, 数据={}, conn_name={}, device_id={}, 类别={}, 串口序号={}, 排队耗时={}微秒, 应答超时={}毫秒",
             config_.device(), frame.size(), bytesToHex(frame), target.connName, target.deviceId,
             priorityName(target.priority), transaction.order(), transaction.waitUs(), timeoutMs);
    // AGC 的帧头、正文和异常应答共用一次等待时间，普通事务仍逐段计时。
    const auto deadline = target.priority == BusPriority::Normal
                              ? Clock::time_point::max()
                              : Clock::now() + std::chrono::milliseconds(timeoutMs);
    status = readResponse(deadline);
  }

  // 合法的 Modbus 异常回包也完整结束了事务。
  if (status.ok() || status.error_code() == grpc::StatusCode::FAILED_PRECONDITION) {
    consecutiveTimeouts_ = 0;
  } else {
    enterRecoveryLocked(txEnd, status);
  }
  return status;
}

grpc::Status SerialBus::ReadCoil(BusTarget target, uint16_t address, bool* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::vector<uint8_t> frame;
  frame.reserve(8);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionReadCoils);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(0x00);
  frame.push_back(0x01);
  appendCrc(&frame);

  std::vector<uint8_t> data;
  auto status = exchange(target, frame, [&](Clock::time_point deadline) {
    return readResponseLocked(deadline, target.deviceId, kFunctionReadCoils, 1, &data);
  });
  if (!status.ok()) {
    return status;
  }
  if (data.empty()) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "线圈响应为空");
  }
  *out = ((data[0] & 0x01) != 0);
  return grpc::Status::OK;
}

grpc::Status SerialBus::ReadHoldingRegister(BusTarget target, uint16_t address, uint16_t* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::vector<uint16_t> values;
  auto status = ReadHoldingRegisters(target, address, 1, &values);
  if (!status.ok()) {
    return status;
  }
  if (values.size() != 1) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "保持寄存器响应数量异常");
  }
  *out = values.front();
  return grpc::Status::OK;
}

grpc::Status SerialBus::ReadHoldingRegisters(BusTarget target,
                                             uint16_t address,
                                             uint16_t quantity,
                                             std::vector<uint16_t>* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (quantity == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "quantity 不能为空");
  }

  std::vector<uint8_t> frame;
  frame.reserve(8);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionReadHoldingRegisters);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(static_cast<uint8_t>((quantity >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(quantity & 0xFF));
  appendCrc(&frame);

  std::vector<uint8_t> data;
  auto status = exchange(target, frame, [&](Clock::time_point deadline) {
    return readResponseLocked(deadline, target.deviceId, kFunctionReadHoldingRegisters, quantity, &data);
  });
  if (!status.ok()) {
    return status;
  }
  if (data.size() != static_cast<size_t>(quantity) * 2) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "保持寄存器响应长度异常");
  }

  out->clear();
  out->reserve(quantity);
  for (uint16_t i = 0; i < quantity; ++i) {
    const size_t offset = static_cast<size_t>(i) * 2;
    const uint16_t value = static_cast<uint16_t>((static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1]);
    out->push_back(value);
  }
  LOG_DEBUG("ModbusRTU 保持寄存器响应解析完成: device={}, address={}, quantity={}, 数据={}",
            config_.device(),
            address,
            quantity,
            bytesToHex(data));
  return grpc::Status::OK;
}

grpc::Status SerialBus::ReadInputRegister(BusTarget target, uint16_t address, uint16_t* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::vector<uint16_t> values;
  auto status = ReadInputRegisters(target, address, 1, &values);
  if (!status.ok()) {
    return status;
  }
  if (values.size() != 1) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "输入寄存器响应数量异常");
  }
  *out = values.front();
  return grpc::Status::OK;
}

grpc::Status SerialBus::WriteSingleCoil(BusTarget target, uint16_t address, bool value) {
  std::vector<uint8_t> frame;
  frame.reserve(8);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionWriteSingleCoil);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(value ? 0xFF : 0x00);
  frame.push_back(0x00);
  appendCrc(&frame);
  LOG_INFO("ModbusRTU 写单线圈请求: 设备={}, 地址={}, 值={}, 报文={}",
           config_.device(), address, value, bytesToHex(frame));
  return exchange(target, frame, [&](Clock::time_point deadline) {
    return readWriteSingleCoilResponseLocked(deadline, target.deviceId, address, value);
  });
}

grpc::Status SerialBus::ReadInputRegisters(BusTarget target,
                                           uint16_t address,
                                           uint16_t quantity,
                                           std::vector<uint16_t>* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (quantity == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "quantity 不能为空");
  }

  std::vector<uint8_t> frame;
  frame.reserve(8);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionReadInputRegisters);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(static_cast<uint8_t>((quantity >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(quantity & 0xFF));
  appendCrc(&frame);

  std::vector<uint8_t> data;
  auto status = exchange(target, frame, [&](Clock::time_point deadline) {
    return readResponseLocked(deadline, target.deviceId, kFunctionReadInputRegisters, quantity, &data);
  });
  if (!status.ok()) {
    return status;
  }
  if (data.size() != static_cast<size_t>(quantity) * 2) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "输入寄存器响应长度异常");
  }

  out->clear();
  out->reserve(quantity);
  for (uint16_t i = 0; i < quantity; ++i) {
    const size_t offset = static_cast<size_t>(i) * 2;
    const uint16_t value = static_cast<uint16_t>((static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1]);
    out->push_back(value);
  }
  LOG_DEBUG("ModbusRTU 输入寄存器响应解析完成: device={}, address={}, quantity={}, 数据={}",
            config_.device(),
            address,
            quantity,
            bytesToHex(data));
  return grpc::Status::OK;
}

grpc::Status SerialBus::WriteSingleRegister(BusTarget target, uint16_t address, uint16_t value) {
  std::vector<uint8_t> frame;
  frame.reserve(8);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionWriteSingleRegister);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(value & 0xFF));
  appendCrc(&frame);

  return exchange(target, frame, [&](Clock::time_point deadline) {
    return readWriteSingleRegisterResponseLocked(deadline, target.deviceId, address, value);
  });
}

grpc::Status SerialBus::WriteMultipleRegisters(BusTarget target,
                                               uint16_t address,
                                               const std::vector<uint16_t>& values) {
  if (values.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "values 不能为空");
  }
  if (values.size() > kMaxWriteMultipleRegistersQuantity) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "写多寄存器数量不能超过 123");
  }

  const auto quantity = static_cast<uint16_t>(values.size());

  std::vector<uint8_t> frame;
  frame.reserve(9 + values.size() * 2);
  frame.push_back(target.deviceId);
  frame.push_back(kFunctionWriteMultipleRegisters);
  frame.push_back(static_cast<uint8_t>((address >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(address & 0xFF));
  frame.push_back(static_cast<uint8_t>((quantity >> 8) & 0xFF));
  frame.push_back(static_cast<uint8_t>(quantity & 0xFF));
  frame.push_back(static_cast<uint8_t>(quantity * 2));
  for (const auto value : values) {
    frame.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(value & 0xFF));
  }
  appendCrc(&frame);

  return exchange(target, frame, [&](Clock::time_point deadline) {
    return readWriteMultipleRegistersResponseLocked(deadline, target.deviceId, address, quantity);
  });
}

grpc::Status SerialBus::openTransportLocked() {
  if (config_.device().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.device 不能为空");
  }
  if (config_.baud_rate() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "serial.baud_rate 不能为空");
  }

  boost::system::error_code ec;
  port_.open(config_.device(), ec);
  if (ec) {
    LOG_ERROR("ModbusRTU 串口打开失败: device={}, 原因={}", config_.device(), ec.message());
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("打开串口失败: {}", ec.message()));
  }

  auto closeOnError = [this]() {
    boost::system::error_code ignore;
    port_.close(ignore);
  };

  port_.set_option(boost::asio::serial_port_base::baud_rate(config_.baud_rate()), ec);
  if (ec) {
    closeOnError();
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("设置 baud_rate 失败: {}", ec.message()));
  }
  port_.set_option(boost::asio::serial_port_base::character_size(config_.data_bits()), ec);
  if (ec) {
    closeOnError();
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("设置 data_bits 失败: {}", ec.message()));
  }

  boost::asio::serial_port_base::parity::type parity = boost::asio::serial_port_base::parity::none;
  if (config_.parity() == ModbusRTUProto::PARITY_ODD) {
    parity = boost::asio::serial_port_base::parity::odd;
  } else if (config_.parity() == ModbusRTUProto::PARITY_EVEN) {
    parity = boost::asio::serial_port_base::parity::even;
  }
  port_.set_option(boost::asio::serial_port_base::parity(parity), ec);
  if (ec) {
    closeOnError();
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("设置 parity 失败: {}", ec.message()));
  }

  boost::asio::serial_port_base::stop_bits::type stopBits = boost::asio::serial_port_base::stop_bits::one;
  if (config_.stop_bits() == ModbusRTUProto::STOP_BITS_TWO) {
    stopBits = boost::asio::serial_port_base::stop_bits::two;
  }
  port_.set_option(boost::asio::serial_port_base::stop_bits(stopBits), ec);
  if (ec) {
    closeOnError();
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("设置 stop_bits 失败: {}", ec.message()));
  }

  port_.set_option(boost::asio::serial_port_base::flow_control(boost::asio::serial_port_base::flow_control::none), ec);
  if (ec) {
    closeOnError();
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("设置 flow_control 失败: {}", ec.message()));
  }

  if (activity_ && !activityOpen_) {
    activity_(SerialEvent::Opened);
    activityOpen_ = true;
  }
  LOG_INFO("ModbusRTU 串口已打开: device={}, baud={}, data_bits={}, parity={}, stop_bits={}",
           config_.device(),
           config_.baud_rate(),
           config_.data_bits(),
           static_cast<int>(config_.parity()),
           static_cast<int>(config_.stop_bits()));
  return grpc::Status::OK;
}

std::chrono::microseconds SerialBus::characterTime(double characters) const {
  const bool hasParity = config_.parity() == ModbusRTUProto::PARITY_EVEN ||
                         config_.parity() == ModbusRTUProto::PARITY_ODD;
  const auto stopBits = config_.stop_bits() == ModbusRTUProto::STOP_BITS_TWO ? 2 : 1;
  const auto bits = 1 + config_.data_bits() + hasParity + stopBits;
  return std::chrono::ceil<std::chrono::microseconds>(
      std::chrono::duration<double>(characters * bits / config_.baud_rate()));
}

grpc::Status SerialBus::waitForIdleLocked() {
  const auto gap = config_.baud_rate() > 19200 ? std::chrono::microseconds(1750) : characterTime(3.5);
  auto idleAt = std::max(Clock::now(), recoveryUntil_) + gap;
  const auto deadline = idleAt + std::chrono::milliseconds(config_.read_timeout_ms());
  size_t discarded = 0;
  std::array<uint8_t, 256> buffer{};
  while (idleAt <= deadline) {
    const auto result = readUntilLocked(buffer.data(), buffer.size(), 1, idleAt);
    if (result.error && !result.timedOut) {
      LOG_WARNING("ModbusRTU 串口等待静默时读取失败: 设备={}, 原因={}", config_.device(), result.error.message());
      return {grpc::StatusCode::UNAVAILABLE, std::format("串口等待静默时读取失败: {}", result.error.message())};
    }
    if (result.bytes > 0) {
      discarded += result.bytes;
      idleAt = std::max(Clock::now(), recoveryUntil_) + gap;
      continue;
    }
    if (!result.timedOut) {
      return {grpc::StatusCode::UNAVAILABLE, "串口等待静默时读取结束"};
    }

    // 定时器和输入就绪可能同时到达，确认取消读取后驱动的接收队列仍为空。
    int available = 0;
    int rc;
    do {
      rc = ::ioctl(port_.native_handle(), FIONREAD, &available);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
      const boost::system::error_code ec(errno, boost::system::generic_category());
      return {grpc::StatusCode::UNAVAILABLE, std::format("检查串口接收队列失败: {}", ec.message())};
    }
    if (available > 0) {
      idleAt = Clock::now() + gap;
      continue;
    }
    if (discarded != 0) {
      LOG_INFO("ModbusRTU 串口已恢复静默: 设备={}, 丢弃字节数={}", config_.device(), discarded);
    }
    return grpc::Status::OK;
  }
  LOG_WARNING("ModbusRTU 串口等待静默超时: 设备={}, 丢弃字节数={}", config_.device(), discarded);
  return {grpc::StatusCode::DEADLINE_EXCEEDED, "串口等待静默超时"};
}

void SerialBus::enterRecoveryLocked(Clock::time_point txEnd, const grpc::Status& status) {
  const auto timeout = std::chrono::milliseconds(config_.read_timeout_ms());
  recoveryUntil_ = std::max(Clock::now(), txEnd) + timeout;
  LOG_WARNING("ModbusRTU 串口事务失败，开始隔离迟到回包: 设备={}, 隔离时间={}ms, 原因={}",
              config_.device(), timeout.count(), status.error_message());
  if (status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED) {
    consecutiveTimeouts_ = 0;
    return;
  }
  if (++consecutiveTimeouts_ < kMaxConsecutiveTimeouts) {
    return;
  }
  // 复用同口的连接可以同时调用 Open，重置和已打开状态必须一起更新。
  std::lock_guard lock(mu_);
  LOG_WARNING("ModbusRTU 串口连续事务超时，准备重置: device={}, 连续超时次数={}",
              config_.device(), consecutiveTimeouts_);
  boost::system::error_code ec;
  port_.close(ec);
  if (ec) {
    LOG_WARNING("ModbusRTU 串口重置关闭失败: device={}, 原因={}", config_.device(), ec.message());
  } else {
    LOG_INFO("ModbusRTU 串口已重置: device={}", config_.device());
  }
  opened_ = false;
  consecutiveTimeouts_ = 0;
}

SerialBus::TimedRead SerialBus::readUntilLocked(uint8_t* data, size_t capacity, size_t minimum,
                                              Clock::time_point deadline) {
  TimedRead result;
  bool completed = false;
  boost::asio::steady_timer timer(io_);
  timer.expires_at(deadline);

  boost::asio::async_read(port_, boost::asio::buffer(data, capacity), boost::asio::transfer_at_least(minimum),
                          [&](const boost::system::error_code& ec, size_t bytes) {
                            result.error = ec;
                            result.bytes = bytes;
                            completed = true;
                            timer.cancel();
                          });
  timer.async_wait([&](const boost::system::error_code& ec) {
    if (!ec && !completed) {
      result.timedOut = true;
      boost::system::error_code ignored;
      port_.cancel(ignored);
    }
  });

  io_.restart();
  io_.run();
  // 恢复期丢弃的字节和校验失败的报文同样代表串口接收活动。
  if (result.bytes && activity_) {
    activity_(SerialEvent::Rx);
  }
  return result;
}

grpc::Status SerialBus::readExactLocked(uint8_t* data, size_t len, Clock::time_point deadline) {
  if (deadline == Clock::time_point::max()) {
    deadline = Clock::now() + std::chrono::milliseconds(config_.read_timeout_ms());
  } else if (Clock::now() >= deadline) {
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "串口读取超时");
  }
  const auto result = readUntilLocked(data, len, len, deadline);
  if (result.timedOut) {
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "串口读取超时");
  }
  if (result.error) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, std::format("串口读取失败: {}", result.error.message()));
  }
  if (result.bytes != len) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "串口读取不完整");
  }
  return grpc::Status::OK;
}

grpc::Status SerialBus::readResponseLocked(
    Clock::time_point deadline,
    uint8_t expectedDeviceId,
    uint8_t expectedFunction,
    uint16_t quantity,
    std::vector<uint8_t>* outData) {
  if (outData == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "outData 为空");
  }
  if (quantity == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "quantity 不能为空");
  }

  std::vector<uint8_t> header(3, 0);
  auto status = readExactLocked(header.data(), header.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  if (header[0] != expectedDeviceId) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
  }

  const uint8_t function = header[1];
  if (function == static_cast<uint8_t>(expectedFunction | 0x80)) {
    std::vector<uint8_t> tail(2, 0);
    auto tailStatus = readExactLocked(tail.data(), tail.size(), deadline);
    if (!tailStatus.ok()) {
      return tailStatus;
    }
    std::vector<uint8_t> frame;
    frame.reserve(header.size() + tail.size());
    frame.insert(frame.end(), header.begin(), header.end());
    frame.insert(frame.end(), tail.begin(), tail.end());
    LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
             config_.device(),
             frame.size(),
             bytesToHex(frame));
    const uint16_t crc = computeCrc(header.data(), header.size());
    const uint16_t respCrc = static_cast<uint16_t>(tail[0]) | (static_cast<uint16_t>(tail[1]) << 8);
    if (crc != respCrc) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "异常响应 CRC 不匹配");
    }
    return MakeReadExceptionStatus(header[2]);
  }

  if (function != expectedFunction) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应功能码不匹配");
  }

  const uint8_t byteCount = header[2];
  const size_t expectedByteCount =
      (expectedFunction == kFunctionReadCoils) ? ((quantity + 7) / 8) : (static_cast<size_t>(quantity) * 2);
  std::vector<uint8_t> body(byteCount + 2, 0);
  status = readExactLocked(body.data(), body.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  std::vector<uint8_t> frame;
  frame.reserve(header.size() + body.size());
  frame.insert(frame.end(), header.begin(), header.end());
  frame.insert(frame.end(), body.begin(), body.end());
  LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
           config_.device(),
           frame.size(),
           bytesToHex(frame));

  const uint16_t crc = computeCrc(frame.data(), frame.size() - 2);
  const uint16_t respCrc = static_cast<uint16_t>(body[byteCount]) | (static_cast<uint16_t>(body[byteCount + 1]) << 8);
  if (crc != respCrc) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应 CRC 不匹配");
  }
  if (byteCount != expectedByteCount) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应字节数不匹配");
  }

  outData->assign(body.begin(), body.begin() + byteCount);
  return grpc::Status::OK;
}

grpc::Status SerialBus::readWriteSingleRegisterResponseLocked(
    Clock::time_point deadline,
    uint8_t expectedDeviceId,
    uint16_t expectedAddress,
    uint16_t expectedValue) {
  std::array<uint8_t, 2> header{};
  auto status = readExactLocked(header.data(), header.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  if (header[1] == static_cast<uint8_t>(kFunctionWriteSingleRegister | 0x80)) {
    if (header[0] != expectedDeviceId) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
    }
    std::array<uint8_t, 3> body{};
    status = readExactLocked(body.data(), body.size(), deadline);
    if (!status.ok()) {
      return status;
    }
    std::vector<uint8_t> frame;
    frame.reserve(header.size() + body.size());
    frame.insert(frame.end(), header.begin(), header.end());
    frame.insert(frame.end(), body.begin(), body.end());
    LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
             config_.device(),
             frame.size(),
             bytesToHex(frame));
    const uint16_t crc = computeCrc(frame.data(), 3);
    const uint16_t respCrc = static_cast<uint16_t>(frame[3]) | (static_cast<uint16_t>(frame[4]) << 8);
    if (crc != respCrc) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "异常响应 CRC 不匹配");
    }
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("Modbus 异常: {}", frame[2]));
  }

  std::array<uint8_t, 6> body{};
  status = readExactLocked(body.data(), body.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  std::vector<uint8_t> frame;
  frame.reserve(header.size() + body.size());
  frame.insert(frame.end(), header.begin(), header.end());
  frame.insert(frame.end(), body.begin(), body.end());
  LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
           config_.device(),
           frame.size(),
           bytesToHex(frame));

  const uint16_t crc = computeCrc(frame.data(), frame.size() - 2);
  const uint16_t respCrc = static_cast<uint16_t>(frame[6]) | (static_cast<uint16_t>(frame[7]) << 8);
  if (crc != respCrc) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应 CRC 不匹配");
  }
  if (frame[0] != expectedDeviceId) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
  }
  if (frame[1] != kFunctionWriteSingleRegister) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应功能码不匹配");
  }
  const uint16_t address = static_cast<uint16_t>((static_cast<uint16_t>(frame[2]) << 8) | frame[3]);
  const uint16_t value = static_cast<uint16_t>((static_cast<uint16_t>(frame[4]) << 8) | frame[5]);
  if (address != expectedAddress) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单寄存器响应地址不匹配");
  }
  if (value != expectedValue) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单寄存器响应值不匹配");
  }
  return grpc::Status::OK;
}

grpc::Status SerialBus::readWriteSingleCoilResponseLocked(
    Clock::time_point deadline, uint8_t expectedDeviceId, uint16_t expectedAddress, bool expectedValue) {
  std::array<uint8_t, 2> header{};
  auto status = readExactLocked(header.data(), header.size(), deadline);
  if (!status.ok()) {
    return status;
  }
  const bool exception = header[1] == static_cast<uint8_t>(kFunctionWriteSingleCoil | 0x80);
  std::array<uint8_t, 6> body{};
  const size_t bodySize = exception ? 3 : 6;
  status = readExactLocked(body.data(), bodySize, deadline);
  if (!status.ok()) {
    return status;
  }
  std::vector<uint8_t> frame;
  frame.reserve(2 + bodySize);
  frame.insert(frame.end(), header.begin(), header.end());
  frame.insert(frame.end(), body.begin(), body.begin() + static_cast<std::ptrdiff_t>(bodySize));
  LOG_INFO("ModbusRTU 写单线圈响应: 设备={}, 地址={}, 值={}, 报文={}",
           config_.device(), expectedAddress, expectedValue, bytesToHex(frame));
  const uint16_t crc = computeCrc(frame.data(), frame.size() - 2);
  const uint16_t respCrc = static_cast<uint16_t>(frame[frame.size() - 2]) |
      (static_cast<uint16_t>(frame[frame.size() - 1]) << 8);
  if (crc != respCrc) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单线圈响应 CRC 不匹配");
  }
  if (frame[0] != expectedDeviceId) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
  }
  if (exception) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("Modbus 异常: {}", frame[2]));
  }
  if (frame[1] != kFunctionWriteSingleCoil) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单线圈响应功能码不匹配");
  }
  const uint16_t address = static_cast<uint16_t>((static_cast<uint16_t>(frame[2]) << 8) | frame[3]);
  const uint16_t wireValue = static_cast<uint16_t>((static_cast<uint16_t>(frame[4]) << 8) | frame[5]);
  if (address != expectedAddress) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单线圈响应地址不匹配");
  }
  const uint16_t expectedWireValue = expectedValue ? 0xFF00 : 0x0000;
  if (wireValue != expectedWireValue) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写单线圈响应值不匹配");
  }
  return grpc::Status::OK;
}

grpc::Status SerialBus::readWriteMultipleRegistersResponseLocked(
    Clock::time_point deadline,
    uint8_t expectedDeviceId,
    uint16_t expectedAddress,
    uint16_t expectedQuantity) {
  std::array<uint8_t, 2> header{};
  auto status = readExactLocked(header.data(), header.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  if (header[1] == static_cast<uint8_t>(kFunctionWriteMultipleRegisters | 0x80)) {
    if (header[0] != expectedDeviceId) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
    }
    std::array<uint8_t, 3> body{};
    status = readExactLocked(body.data(), body.size(), deadline);
    if (!status.ok()) {
      return status;
    }
    std::vector<uint8_t> frame;
    frame.reserve(header.size() + body.size());
    frame.insert(frame.end(), header.begin(), header.end());
    frame.insert(frame.end(), body.begin(), body.end());
    LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
             config_.device(),
             frame.size(),
             bytesToHex(frame));
    const uint16_t crc = computeCrc(frame.data(), 3);
    const uint16_t respCrc = static_cast<uint16_t>(frame[3]) | (static_cast<uint16_t>(frame[4]) << 8);
    if (crc != respCrc) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "异常响应 CRC 不匹配");
    }
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("Modbus 异常: {}", frame[2]));
  }

  std::array<uint8_t, 6> body{};
  status = readExactLocked(body.data(), body.size(), deadline);
  if (!status.ok()) {
    return status;
  }

  std::vector<uint8_t> frame;
  frame.reserve(header.size() + body.size());
  frame.insert(frame.end(), header.begin(), header.end());
  frame.insert(frame.end(), body.begin(), body.end());
  LOG_INFO("ModbusRTU 报文接收: 设备={}, 长度={}, 数据={}",
           config_.device(),
           frame.size(),
           bytesToHex(frame));

  const uint16_t crc = computeCrc(frame.data(), frame.size() - 2);
  const uint16_t respCrc = static_cast<uint16_t>(frame[6]) | (static_cast<uint16_t>(frame[7]) << 8);
  if (crc != respCrc) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应 CRC 不匹配");
  }
  if (frame[0] != expectedDeviceId) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应设备地址不匹配");
  }
  if (frame[1] != kFunctionWriteMultipleRegisters) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "响应功能码不匹配");
  }
  const uint16_t address = static_cast<uint16_t>((static_cast<uint16_t>(frame[2]) << 8) | frame[3]);
  const uint16_t quantity = static_cast<uint16_t>((static_cast<uint16_t>(frame[4]) << 8) | frame[5]);
  if (address != expectedAddress) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写多寄存器响应地址不匹配");
  }
  if (quantity != expectedQuantity) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "写多寄存器响应数量不匹配");
  }
  return grpc::Status::OK;
}

uint16_t SerialBus::computeCrc(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= static_cast<uint16_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      if (crc & 0x0001) {
        crc = static_cast<uint16_t>((crc >> 1) ^ 0xA001);
      } else {
        crc = static_cast<uint16_t>(crc >> 1);
      }
    }
  }
  return crc;
}

void SerialBus::appendCrc(std::vector<uint8_t>* frame) {
  if (frame == nullptr) {
    return;
  }
  const uint16_t crc = computeCrc(frame->data(), frame->size());
  frame->push_back(static_cast<uint8_t>(crc & 0xFF));
  frame->push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
}

}  // namespace ModbusRTU
