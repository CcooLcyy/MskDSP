#pragma once

#include <cstdint>
#include <string_view>

#include "DataCenter.pb.h"
#include "mskdsp/Decimal20.hpp"

namespace AGVC {

// 同一组在命令排队期间可能被重建或修改。由组管理器在输出锁和组锁内核对当前参数。
template <typename Signal>
bool MatchesUpperSetpoint(const DataCenterProto::ExecuteCommandRequest &request, uint32_t connId,
                          DataCenterProto::AgvcSetpointSpec::Kind kind, uint32_t controlMode,
                          const Signal &signal, bool delta = false, uint32_t deltaBase = 0,
                          std::string_view baseTag = {}) {
  const auto &spec = request.agvc_setpoint_spec();
  const auto module = kind == DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER ? "AGC" : "AVC";
  if (!request.value().has_decimal_value() || connId == 0 || request.dst().conn_id() != connId ||
      request.dst().module_name() != module || request.dst().tag() != signal.tag() ||
      spec.kind() != kind || spec.control_mode() != controlMode || spec.unit() != signal.unit() ||
      spec.delta() != delta || spec.delta_base() != (delta ? deltaBase : 0) ||
      spec.base_tag() != (delta && deltaBase == 3 ? baseTag : std::string_view{})) {
    return false;
  }

  // 以精确数值比较，允许 0.5 和 0.50 等价；两侧的零倍率均按协议缺省倍率 1 处理。
  using mskdsp::numeric::Decimal20;
  using mskdsp::numeric::ParseConfiguredDecimal;
  auto scale = ParseConfiguredDecimal(signal.scale_decimal(), signal.scale());
  auto sentScale = Decimal20::Parse(spec.scale_decimal());
  const auto offset = ParseConfiguredDecimal(signal.offset_decimal(), signal.offset());
  const auto sentOffset = Decimal20::Parse(spec.offset_decimal());
  if (!scale || !sentScale || !offset || !sentOffset) return false;
  if (scale->IsZero()) scale = Decimal20::FromInt64(1);
  if (sentScale->IsZero()) sentScale = Decimal20::FromInt64(1);
  return *scale == *sentScale && *offset == *sentOffset;
}

}  // namespace AGVC
