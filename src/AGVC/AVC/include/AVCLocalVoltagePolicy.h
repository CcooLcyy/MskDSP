#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "AVCNumeric.hpp"

namespace AVC {

struct LocalVoltageBand {
  uint32_t endMinute;
  numeric::Decimal lower;
  numeric::Decimal upper;
  numeric::Decimal margin;
  numeric::Decimal lowStop;
  numeric::Decimal highStop;
};

struct LocalVoltagePolicy {
  numeric::Decimal kp;
  std::vector<LocalVoltageBand> bands;
  uint32_t BandIndex(uint32_t minute) const;
};

std::expected<LocalVoltagePolicy, std::string> ParseLocalVoltagePolicy(const AVCProto::LocalVoltagePolicy& policy);

class LocalVoltageEvaluator {
 public:
  void SelectBand(const LocalVoltagePolicy& policy, uint32_t minute);
  std::optional<numeric::Decimal> TargetVoltage(
      const LocalVoltagePolicy& policy, uint32_t minute, const numeric::Decimal& measured);
  void Reset();

 private:
  enum class Direction { None, Low, High };
  std::optional<uint32_t> bandIndex_;
  std::optional<uint32_t> lastMinute_;
  Direction direction_{Direction::None};
};

}  // namespace AVC
