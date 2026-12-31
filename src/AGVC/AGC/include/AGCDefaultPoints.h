#pragma once

#include <google/protobuf/repeated_field.h>

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "AGC.pb.h"
#include "mskdsp/Decimal20.hpp"

namespace AGC {

struct DefaultPointDefinition {
  AGCProto::DefaultPointKind kind;
  std::string_view tag;
  std::string_view name;
  std::string_view description;
};

std::span<const DefaultPointDefinition> DefaultPointDefinitions();
bool IsReservedDefaultPointTag(std::string_view tag);
void FillDefaultPointInfos(google::protobuf::RepeatedPtrField<AGCProto::DefaultPointInfo> *out);
// 与成员索引一一对应，不可控、缺少唯一设点或回显标签冲突的位置留空。
std::vector<std::string> MemberCommandEchoTags(const AGCProto::GroupConfig &config);
mskdsp::numeric::Decimal20 ComputeInstalledCapacityKw(const AGCProto::GroupConfig &config);

}  // namespace AGC
