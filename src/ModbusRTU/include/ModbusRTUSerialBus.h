#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/serial_port.hpp>
#include <boost/system/error_code.hpp>
#include <grpcpp/support/status.h>

#include "ModbusRTUBus.h"
#include "ModbusRTUPanel.h"
#include "ModbusRTU.pb.h"

namespace ModbusRTU {

class SerialBus : public Bus {
public:
  explicit SerialBus(ModbusRTUProto::SerialConfig config, SerialActivity activity = {});
  ~SerialBus() override;

  grpc::Status Open() override;
  void Close() override;

  grpc::Status ReadCoil(BusTarget target, uint16_t address, bool* out) override;
  grpc::Status ReadHoldingRegister(BusTarget target, uint16_t address, uint16_t* out) override;
  grpc::Status ReadHoldingRegisters(BusTarget target, uint16_t address, uint16_t quantity, std::vector<uint16_t>* out) override;
  grpc::Status ReadInputRegister(BusTarget target, uint16_t address, uint16_t* out) override;
  grpc::Status ReadInputRegisters(BusTarget target, uint16_t address, uint16_t quantity, std::vector<uint16_t>* out) override;
  grpc::Status WriteSingleCoil(BusTarget target, uint16_t address, bool value) override;
  grpc::Status WriteSingleRegister(BusTarget target, uint16_t address, uint16_t value) override;
  grpc::Status WriteMultipleRegisters(BusTarget target,
                                      uint16_t address,
                                      const std::vector<uint16_t>& values) override;

  static uint16_t computeCrc(const uint8_t* data, size_t len);
  static void appendCrc(std::vector<uint8_t>* frame);

  const ModbusRTUProto::SerialConfig& config() const;

private:
  using Clock = std::chrono::steady_clock;

  struct TimedRead {
    boost::system::error_code error;
    std::size_t bytes = 0;
    bool timedOut = false;
  };

  grpc::Status ensureOpenLocked();
  std::chrono::microseconds characterTime(double characters) const;
  grpc::Status waitForIdleLocked();
  template <typename ReadResponse>
  grpc::Status exchangeLocked(const std::vector<uint8_t>& frame, ReadResponse readResponse);
  void enterRecoveryLocked(Clock::time_point txEnd, const grpc::Status& status);
  TimedRead readUntilLocked(uint8_t* data, std::size_t capacity, std::size_t minimum, Clock::time_point deadline);
  grpc::Status readExactLocked(uint8_t* data,
                               size_t len,
                               std::chrono::milliseconds timeout);
  grpc::Status readResponseLocked(
      uint8_t expectedDeviceId,
      uint8_t expectedFunction,
      uint16_t quantity,
      std::vector<uint8_t>* outData);
  grpc::Status readWriteSingleRegisterResponseLocked(
      uint8_t expectedDeviceId,
      uint16_t expectedAddress,
      uint16_t expectedValue);
  grpc::Status readWriteSingleCoilResponseLocked(
      uint8_t expectedDeviceId,
      uint16_t expectedAddress,
      bool expectedValue);
  grpc::Status readWriteMultipleRegistersResponseLocked(
      uint8_t expectedDeviceId,
      uint16_t expectedAddress,
      uint16_t expectedQuantity);

  ModbusRTUProto::SerialConfig config_;
  boost::asio::io_context io_;
  boost::asio::serial_port port_;
  std::mutex mu_;
  SerialActivity activity_;
  bool activityOpen_ = false;
  bool opened_ = false;
  size_t consecutiveTimeouts_ = 0;
  Clock::time_point recoveryUntil_ = Clock::time_point::min();
};

}  // namespace ModbusRTU
