#pragma once

#include <cstdint>
#include <optional>

#include "DataCenter.pb.h"
#include "ModbusRTUPointTable.h"
#include "mskdsp/Decimal20.hpp"

namespace ModbusRTU {

// 每次写成功后只解析一次。读点已按协议点表解码，此处只处理 AGC 成员的第二层换算。
struct PowerReadTarget {
  using Decimal = mskdsp::numeric::Decimal20;
  Decimal scale;
  Decimal offset;
  Decimal targetKw;

  static std::optional<PowerReadTarget> Resolve(const DataCenterProto::AgcPowerDispatch& dispatch,
                                                const DataCenterProto::AgcPowerFeedback& feedback) {
    if (!dispatch.has_read_target() || (dispatch.absolute() && !feedback.has_write_grid())) return std::nullopt;
    const auto& spec = dispatch.read_target();
    const auto scale = Decimal::Parse(spec.scale_decimal());
    const auto offset = Decimal::Parse(spec.offset_decimal());
    // 绝对写按实际寄存器码判断，增量只能与 AGC 明确提供的绝对目标比较。
    const auto target = Decimal::Parse(dispatch.absolute() ? feedback.write_grid().setpoint_decimal()
                                                           : spec.absolute_target_kw_decimal());
    if (!scale || scale->IsZero() || !offset || !target) return std::nullopt;
    return PowerReadTarget{*scale, *offset, *target};
  }

  bool Reached(const Decimal& sample) const {
    const auto measured = mskdsp::numeric::ApplyEngineering(sample, scale, offset);
    return measured && *measured == targetKw;
  }
};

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
