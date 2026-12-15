#pragma once

#include <cstdint>
#include <optional>

#include "ModbusRTUPointTable.h"

namespace ModbusRTU {

// 点读与显式抄读共用同一份定位结果，地址在这里统一转换为报文使用的零基地址。
struct PowerRead {
  PointTable::Point point;
  uint16_t start;
  uint16_t quantity;
  uint16_t offset;

  static std::optional<PowerRead> Resolve(const ModbusRTUProto::LinkConfig& config,
                                          const PointTable::Point& point) {
    if ((config.transport_type() != ModbusRTUProto::TRANSPORT_SERIAL &&
         config.transport_type() != ModbusRTUProto::TRANSPORT_MQTT_UART) ||
        (point.function != ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS &&
         point.function != ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS) ||
        point.type == ModbusRTUProto::DATA_TYPE_BOOL || point.regCount == 0 || point.regCount > 2) {
      return std::nullopt;
    }
    const uint32_t base = config.address_base() == ModbusRTUProto::ADDRESS_BASE_ONE ? 1u : 0u;
    if (point.address < base || point.address - base > 65536u - point.regCount) return std::nullopt;
    uint32_t start = point.address;
    uint32_t quantity = point.regCount;
    if (config.read_plan().mode() == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      // 设备可能只支持按配置区间读，优先选择完整覆盖该点的最小块。
      quantity = 0;
      for (const auto& block : config.read_plan().blocks()) {
        if (block.function() != point.function || block.start() < base || block.start() > point.address ||
            block.quantity() < point.address - block.start() + point.regCount ||
            block.quantity() > 125 || block.start() - base > 65536u - block.quantity()) {
          continue;
        }
        if (quantity == 0 || block.quantity() < quantity) {
          start = block.start();
          quantity = block.quantity();
        }
      }
      if (quantity == 0) return std::nullopt;
    }
    return PowerRead{point, static_cast<uint16_t>(start - base), static_cast<uint16_t>(quantity),
                     static_cast<uint16_t>(point.address - start)};
  }
};

}  // ModbusRTU 命名空间结束
