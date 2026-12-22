#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "AGCControl.h"
#include "AgcWriteRegistry.h"

namespace AGC {

struct StepAllocation {
  std::vector<Decimal> targetsKw;
  size_t nextIndex{0};
  Decimal totalKw{};
};

// 只在整组误差严格减小时替换连续分配。轮换起点由调用方在发布成功后保存。
// 满足全部条件但无需重分配时，也返回可供判稳使用的步长；不适用时清空。
std::optional<StepAllocation> AllocateWriteSteps(
    const AGCProto::GroupConfig &config, const ControlInput &input, const ControlOutput &output,
    const std::vector<mskdsp::agc::WritePointSpec> &points, size_t firstIndex,
    std::optional<Decimal> *detectedStepKw = nullptr);

}  // namespace AGC
