#pragma once

#include <cstdint>
#include <string>

#include "DataCenter.pb.h"

// 模拟 DataCenter 转交给 AGC/AVC 的上位机指令。此时工程量已反算为组输入值。
inline DataCenterProto::ExecuteCommandRequest MakeUpperSetpoint(
    DataCenterProto::AgvcSetpointSpec::Kind kind, const std::string &groupName, uint32_t connId,
    const std::string &tag, const std::string &unit, const std::string &raw) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_src()->set_module_name("MskDSPUpper");
  request.mutable_src()->set_conn_name("手动调节");
  request.mutable_src()->set_tag("上位机调节");
  request.mutable_dst()->set_module_name(kind == DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER ? "AGC" : "AVC");
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_tag(tag);
  request.mutable_value()->set_decimal_value(raw);
  request.set_quality(DataCenterProto::QUALITY_GOOD);
  request.set_request_id("upper-test");
  auto *spec = request.mutable_agvc_setpoint_spec();
  spec->set_kind(kind);
  spec->set_unit(unit);
  spec->set_scale_decimal("1");
  spec->set_offset_decimal("0");
  return request;
}
