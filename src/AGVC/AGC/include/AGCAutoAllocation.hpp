#pragma once

#include "AGCControl.h"

namespace AGC {

// 轮换只跟随成功发布的新目标，独立于反馈补偿的轮换位置。
struct WriteStepCursor {
  std::optional<Decimal> lastTargetKw;
  size_t firstIndex{0};
  size_t nextIndex{0};
  uint64_t controlRevision{0};
  uint64_t writePointRevision{0};

  void Published(const ControlOutput &output);
};

void ApplyAutomaticSteps(uint32_t connId, const AGCProto::GroupConfig &config, const ControlInput &input,
                         const WriteStepCursor &cursor, ControlOutput &output);

}  // namespace AGC
