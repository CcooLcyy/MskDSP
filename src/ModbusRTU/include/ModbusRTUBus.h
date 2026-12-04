#pragma once

#include <cstdint>
#include <format>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

namespace ModbusRTU {

// 只有完成地址、功能码、长度和 CRC 核对的读异常响应携带该标记。
inline constexpr char kReadExceptionDetails[] = "modbusrtu.read.exception";

inline grpc::Status MakeReadExceptionStatus(uint8_t exceptionCode) {
  return {grpc::StatusCode::FAILED_PRECONDITION,
          std::format("Modbus 异常: {}", exceptionCode), kReadExceptionDetails};
}

inline bool IsReadExceptionStatus(const grpc::Status& status) {
  return status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
         status.error_details() == kReadExceptionDetails;
}

struct BusTarget {
  BusTarget(uint8_t deviceId, std::string_view connName = {}) : deviceId(deviceId), connName(connName) {}

  uint8_t deviceId;
  std::string_view connName;
};

class Bus {
public:
  virtual ~Bus() = default;

  virtual grpc::Status Open() = 0;
  virtual void Close() = 0;

  virtual grpc::Status ReadCoil(BusTarget target, uint16_t address, bool* out) = 0;
  virtual grpc::Status ReadHoldingRegister(BusTarget target, uint16_t address, uint16_t* out) = 0;
  virtual grpc::Status ReadHoldingRegisters(BusTarget target,
                                            uint16_t address,
                                            uint16_t quantity,
                                            std::vector<uint16_t>* out) = 0;
  virtual grpc::Status ReadInputRegister(BusTarget target, uint16_t address, uint16_t* out) = 0;
  virtual grpc::Status ReadInputRegisters(BusTarget target,
                                          uint16_t address,
                                          uint16_t quantity,
                                          std::vector<uint16_t>* out) = 0;
  virtual grpc::Status WriteSingleCoil(BusTarget target, uint16_t address, bool value) = 0;
  virtual grpc::Status WriteSingleRegister(BusTarget target, uint16_t address, uint16_t value) = 0;
  virtual grpc::Status WriteMultipleRegisters(BusTarget target,
                                              uint16_t address,
                                              const std::vector<uint16_t>& values) = 0;
};

}  // namespace ModbusRTU
