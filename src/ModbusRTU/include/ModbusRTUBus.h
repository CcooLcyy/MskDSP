#pragma once

#include <atomic>
#include <cstdint>
#include <format>
#include <stop_token>
#include <string_view>
#include <utility>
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

// 仅 MQTT 透传使用业务优先级。未关联的读写共用普通队列。
enum class BusPriority { Normal, AgcControl, AgcFeedback };

struct BusTarget {
  BusTarget(uint8_t deviceId, std::string_view connName = {}, std::stop_token stopToken = {},
            BusPriority priority = BusPriority::Normal)
      : deviceId(deviceId), connName(connName), stopToken(std::move(stopToken)), priority(priority) {}

  uint8_t deviceId;
  std::string_view connName;
  // MQTT 透传允许撤销尚未提交的读和可替换的有功设点，普通写及在途事务不受影响。
  std::stop_token stopToken;
  BusPriority priority;
  // 仅在同步调用内写入 MQTT 串口提交顺序，未发送为 0；直连串口不填写。
  uint64_t *transactionOrder = nullptr;
  // 同一写点的同步和订阅写共用提交序号。回读只有在写点未被再次写入时才可提交。
  std::atomic<uint64_t> *lastWriteOrder = nullptr;
  uint64_t expectedWriteOrder = 0;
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
