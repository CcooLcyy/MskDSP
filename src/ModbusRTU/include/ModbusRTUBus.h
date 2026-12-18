#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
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

// 直连与 MQTT 透传共用业务优先级，未关联的读写共用普通队列。
enum class BusPriority { Normal, AgcControl, AgcFeedback };

// 按优先级从高到低连续排列。前两级保证先覆盖所有设备，再集中重读缺少实测的设备。
enum class AgcReadStage { ConfirmedFirst, UnconfirmedFirst, MissingRetry, FollowUp };

inline std::string_view agcReadStageName(AgcReadStage stage) {
  switch (stage) {
    case AgcReadStage::ConfirmedFirst: return "写已确认首读";
    case AgcReadStage::UnconfirmedFirst: return "写未确认首读";
    case AgcReadStage::MissingRetry: return "缺测重读";
    case AgcReadStage::FollowUp: return "已有实测补读";
  }
  return "未知阶段";
}

struct BusTarget {
  BusTarget(uint8_t deviceId, std::string_view connName = {}, std::stop_token stopToken = {},
            BusPriority priority = BusPriority::Normal)
      : deviceId(deviceId), connName(connName), stopToken(std::move(stopToken)), priority(priority) {}

  uint8_t deviceId;
  std::string_view connName;
  // 允许撤销尚未提交的读和可替换的有功设点，普通写及在途事务不受影响。
  std::stop_token stopToken;
  BusPriority priority;
  // 仅对已配对的有功写生效，已排队的失败重试先于后续首次写。
  bool retryWrite = false;
  // 仅对有功优先读生效，阶段与当前任务的 beginFeedback 参数一致。
  AgcReadStage readStage = AgcReadStage::ConfirmedFirst;
  // 仅在同步调用内写入当前串口的事务提交序号，未提交为 0。
  uint64_t *transactionOrder = nullptr;
  // 取得总线时最后一笔已提交序号。发帧前失败也能据此辨别后续成功的回读。
  uint64_t *precedingOrder = nullptr;
  // 同一写点的同步和订阅写共用提交序号。重试和回读仅在原写序号仍有效时提交，重试写再更新序号。
  std::atomic<uint64_t> *lastWriteOrder = nullptr;
  uint64_t expectedWriteOrder = 0;
  // 仅限制有功事务的提交时刻。已发出的事务按 responseTimeoutMs 等待应答。
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();

  // 只限制本次有功控制或反馈的应答等待，不修改共享串口的配置。
  uint32_t responseTimeoutMs(uint32_t configuredMs) const {
    if (priority == BusPriority::Normal) return configuredMs;
    return configuredMs == 0 || configuredMs > 1000 ? 1000 : configuredMs;
  }
};

// 由已取出设点的写线程持有，释放任务前必须保持对应总线存活。
class AgcTask {
public:
  virtual ~AgcTask() = default;
  // 每笔读前切换到对应阶段，重复登记同一阶段不增加任务数。
  virtual void beginFeedback(AgcReadStage stage = AgcReadStage::ConfirmedFirst) = 0;
};

class Bus {
public:
  virtual ~Bus() = default;

  virtual grpc::Status Open() = 0;
  virtual void Close() = 0;
  // 仅共享串口需要跨事务调度。复用总线接口的其他传输保持原行为。
  virtual std::unique_ptr<AgcTask> beginAgcWrite() { return {}; }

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
