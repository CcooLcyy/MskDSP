#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

#include "ModbusRTUBus.h"
#include "ModbusRTUMqttClient.h"
#include "ModbusRTU.pb.h"

namespace ModbusRTU {

class MqttBus : public Bus {
public:
  MqttBus(ModbusRTUProto::LinkConfig config, MqttClient* client);

  grpc::Status Open() override;
  void Close() override;

  grpc::Status ReadCoil(BusTarget target, uint16_t address, bool* out) override;
  grpc::Status ReadHoldingRegister(BusTarget target, uint16_t address, uint16_t* out) override;
  grpc::Status ReadHoldingRegisters(BusTarget target,
                                    uint16_t address,
                                    uint16_t quantity,
                                    std::vector<uint16_t>* out) override;
  grpc::Status ReadInputRegister(BusTarget target, uint16_t address, uint16_t* out) override;
  grpc::Status ReadInputRegisters(BusTarget target,
                                  uint16_t address,
                                  uint16_t quantity,
                                  std::vector<uint16_t>* out) override;
  grpc::Status WriteSingleCoil(BusTarget target, uint16_t address, bool value) override;
  grpc::Status WriteSingleRegister(BusTarget target, uint16_t address, uint16_t value) override;
  grpc::Status WriteMultipleRegisters(BusTarget target,
                                      uint16_t address,
                                      const std::vector<uint16_t>& values) override;

private:
  friend struct MqttBusTestAccess;
  class Transaction;
  struct WaitQueue {
    explicit WaitQueue(std::size_t limit) : quota(limit) {}
    const std::size_t quota;
    std::size_t served = 0;
    uint64_t submitted = 0;
    int64_t longestWaitUs = 0;
    std::list<std::condition_variable_any> waiters;
  };
  WaitQueue &queueFor(BusPriority priority);
  void wakeNextLocked();
  grpc::Status cancelledBeforeSend(const BusTarget &target) const;
  grpc::Status ensureOpenLocked();
  grpc::Status sendFrame(Transaction &transaction, BusTarget target, const std::vector<uint8_t>& frame,
                         std::vector<uint8_t>* outFrame);
  grpc::Status parseReadResponse(const std::vector<uint8_t>& frame,
                                 uint8_t expectedDeviceId,
                                 uint8_t expectedFunction,
                                 uint16_t quantity,
                                 std::vector<uint8_t>* outData) const;
  grpc::Status parseWriteSingleRegisterResponse(const std::vector<uint8_t>& frame,
                                                uint8_t expectedDeviceId,
                                                uint16_t expectedAddress,
                                                uint16_t expectedValue) const;
  grpc::Status parseWriteSingleCoilResponse(const std::vector<uint8_t>& frame,
                                            uint8_t expectedDeviceId,
                                            uint16_t expectedAddress,
                                            bool expectedValue) const;
  grpc::Status parseWriteMultipleRegistersResponse(const std::vector<uint8_t>& frame,
                                                   uint8_t expectedDeviceId,
                                                   uint16_t expectedAddress,
                                                   uint16_t expectedQuantity) const;
  std::string requestTopic() const;
  std::string responseTopic() const;
  static std::string formatTimestamp();
  static uint64_t nowMs();
  static std::string base64Encode(const std::vector<uint8_t>& data);
  static bool base64Decode(std::string_view text, std::vector<uint8_t>* out);
  static int32_t parseStatusCode(const boost::json::value& value, bool* ok);
  static std::string serialParityToText(ModbusRTUProto::Parity parity);
  static uint32_t serialStopBitsToNumber(ModbusRTUProto::StopBits stopBits);
  static std::string trimAscii(std::string text);
  static std::string toLowerAscii(std::string text);
  static bool parseInt32Text(const std::string& text, int32_t* out);
  static std::string bytesToHex(const std::vector<uint8_t>& data);

  ModbusRTUProto::LinkConfig config_;
  MqttClient* client_ = nullptr;
  // 短时持锁维护占用状态，等待 MQTT 应答期间允许其他轮询读响应停止信号。
  std::mutex mu_;
  // 每口独立分配事务额度，各类内部先进先出，普通读写共用一队。
  WaitQueue controlQueue_{8};
  WaitQueue feedbackQueue_{4};
  WaitQueue normalQueue_{2};
  // 通知到重新持锁之间保留已选节点，后来者不能抢走它的机会。
  std::condition_variable_any *granted_ = nullptr;
  std::condition_variable drained_;
  std::size_t waitingReads_ = 0;
  std::size_t waitingWrites_ = 0;
  bool inFlight_ = false;
  bool opened_ = false;
  uint64_t lastTransactionOrder_ = 0;
  static std::atomic<uint64_t> tokenCounter_;
};

}  // namespace ModbusRTU
