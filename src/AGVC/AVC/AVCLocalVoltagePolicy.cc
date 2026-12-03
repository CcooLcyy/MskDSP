#include "AVCLocalVoltagePolicy.h"

#include <algorithm>
#include <format>

namespace AVC {
namespace {

using numeric::Decimal;
using Integer = boost::multiprecision::cpp_int;

Integer positiveUnits(const Decimal& value) {
  Integer units = 0;
  for (const char digit : value.ToFixedString()) {
    if (digit != '.') {
      units *= 10;
      units += digit - '0';
    }
  }
  return units;
}

std::expected<Decimal, numeric::DecimalError> automaticMargin(const Decimal& width, const Decimal& resolution) {
  const auto widthUnits = positiveUnits(width);
  const auto resolutionUnits = positiveUnits(resolution);
  const Integer divisor = 5 * resolutionUnits;
  const Integer marginUnits = ((widthUnits + divisor - 1) / divisor) * resolutionUnits;
  auto text = marginUnits.str();
  constexpr auto fractionalDigits = Decimal::kFractionalDigits;
  if (text.size() <= fractionalDigits) {
    text.insert(0, fractionalDigits + 1 - text.size(), '0');
  }
  text.insert(text.size() - fractionalDigits, 1, '.');
  return Decimal::Parse(text);
}

}  // namespace

uint32_t LocalVoltagePolicy::BandIndex(uint32_t minute) const {
  const auto band = std::ranges::find_if(bands, [minute](const auto& candidate) {
    return minute < candidate.endMinute;
  });
  return static_cast<uint32_t>(band - bands.begin());
}

std::expected<LocalVoltagePolicy, std::string> ParseLocalVoltagePolicy(const AVCProto::LocalVoltagePolicy& policy) {
  const auto kp = Decimal::Parse(policy.kp());
  if (!kp || *kp <= numeric::Zero()) {
    return std::unexpected("就地策略比例系数必须是正数");
  }
  const bool automatic = policy.manual_margin().empty();
  const auto marginParameter = Decimal::Parse(automatic ? policy.measurement_resolution() : policy.manual_margin());
  if (!marginParameter || *marginParameter <= numeric::Zero()) {
    return std::unexpected(automatic ? "自动裕量要求正的电压量测分辨率" : "手动裕量必须是正数");
  }

  LocalVoltagePolicy parsed{.kp = *kp, .bands = {}};
  uint32_t expectedStart = 0;
  for (const auto& band : policy.bands()) {
    if (band.start_minute() != expectedStart || band.end_minute() <= expectedStart || band.end_minute() > 1440) {
      return std::unexpected("就地策略时段必须按时间顺序连续覆盖全天，不允许重叠或空档");
    }
    expectedStart = band.end_minute();
    const auto lower = Decimal::Parse(band.lower_voltage());
    const auto upper = Decimal::Parse(band.upper_voltage());
    if (!lower || !upper || *lower < numeric::Zero() || *lower >= *upper) {
      return std::unexpected(std::format("就地策略时段 {} 的电压下限必须非负且小于上限", parsed.bands.size() + 1));
    }
    const auto width = upper->Subtract(*lower);
    if (!width) {
      return std::unexpected("就地策略电压区间宽度超出计算范围");
    }
    const auto margin = automatic ? automaticMargin(*width, *marginParameter) : marginParameter;
    if (!margin) {
      return std::unexpected("就地策略电压裕量超出计算范围");
    }
    const auto lowStop = lower->Add(*margin);
    const auto highStop = upper->Subtract(*margin);
    if (!lowStop || !highStop || *lowStop >= *highStop) {
      return std::unexpected(std::format("就地策略时段 {} 的裕量须小于区间宽度的一半", parsed.bands.size() + 1));
    }
    parsed.bands.push_back({band.end_minute(), *lower, *upper, *margin, *lowStop, *highStop});
  }
  if (expectedStart != 1440) {
    return std::unexpected("就地策略时段必须覆盖至 24:00");
  }
  return parsed;
}

void LocalVoltageEvaluator::SelectBand(const LocalVoltagePolicy& policy, uint32_t minute) {
  const auto index = policy.BandIndex(minute);
  if (index >= policy.bands.size()) {
    Reset();
    return;
  }
  if (index != bandIndex_ || (lastMinute_ && minute < *lastMinute_)) {
    direction_ = Direction::None;
  }
  bandIndex_ = index;
  lastMinute_ = minute;
}

std::optional<Decimal> LocalVoltageEvaluator::TargetVoltage(
    const LocalVoltagePolicy& policy, uint32_t minute, const Decimal& measured) {
  SelectBand(policy, minute);
  if (!bandIndex_) {
    return std::nullopt;
  }
  const auto& band = policy.bands[*bandIndex_];
  if (measured < band.lower) {
    direction_ = Direction::Low;
  } else if (measured > band.upper) {
    direction_ = Direction::High;
  }
  if (direction_ == Direction::Low && measured < band.lowStop) {
    return band.lowStop;
  }
  if (direction_ == Direction::High && measured > band.highStop) {
    return band.highStop;
  }
  direction_ = Direction::None;
  return std::nullopt;
}

void LocalVoltageEvaluator::Reset() {
  bandIndex_.reset();
  lastMinute_.reset();
  direction_ = Direction::None;
}

}  // namespace AVC
