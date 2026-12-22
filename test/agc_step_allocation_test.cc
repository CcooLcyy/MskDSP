#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "AGCStepAllocation.hpp"

namespace {

using AGC::Decimal;
using mskdsp::agc::WritePointSpec;

Decimal D(std::string_view text) { return Decimal::Parse(text).value(); }

class AgcStepAllocationTest : public testing::Test {
 protected:
  void Configure(int count = 4, std::string_view step = "1") {
    config.set_group_name("整步分配");
    config.set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
    config.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
    config.mutable_p_cmd()->mutable_signal()->set_tag("总有功");
    for (int i = 0; i < count; ++i) {
      auto *member = config.add_members();
      member->set_member_name(std::to_string(i));
      member->set_controllable(true);
      member->set_capacity_kw(60);
      member->set_weight(1);
      member->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
      member->mutable_p_set()->mutable_signal()->set_tag("设点" + std::to_string(i));
      points.push_back(WritePointSpec{D(step), Decimal{}, 0, 65535});
    }
    input.hasCmdRaw = true;
  }

  std::optional<AGC::StepAllocation> Allocate(std::string_view command, size_t first = 0) {
    input.cmdRaw = D(command);
    const auto output = AGC::ComputeControlOutput(config, input, AGVC::WeightedStrategy{});
    EXPECT_TRUE(output);
    if (!output) return std::nullopt;
    return AGC::AllocateWriteSteps(config, input, *output, points, first, &detectedStepKw);
  }

  AGCProto::GroupConfig config;
  AGC::ControlInput input;
  std::vector<WritePointSpec> points;
  std::optional<Decimal> detectedStepKw;
};

// 验证：未试写、无历史反馈时，不同总指令不再全部取成同一个百分比。
TEST_F(AgcStepAllocationTest, InitialAllocationUsesAdjacentCodes) {
  Configure(48, "0.66");
  const auto lower = Allocate("210");
  ASSERT_TRUE(lower);
  EXPECT_EQ(lower->totalKw, D("209.88"));
  EXPECT_EQ(std::count(lower->targetsKw.begin(), lower->targetsKw.end(), D("3.96")), 18);
  EXPECT_EQ(std::count(lower->targetsKw.begin(), lower->targetsKw.end(), D("4.62")), 30);
  const auto higher = Allocate("234");
  ASSERT_TRUE(higher);
  EXPECT_EQ(higher->totalKw, D("234.30"));
  EXPECT_EQ(std::count(higher->targetsKw.begin(), higher->targetsKw.end(), D("4.62")), 29);
  EXPECT_EQ(std::count(higher->targetsKw.begin(), higher->targetsKw.end(), D("5.28")), 19);
}

// 验证：均分除不尽时，原分配器已将尾差归入最后一台，仍能识别正常档位。
TEST_F(AgcStepAllocationTest, RepeatingDecimalSharesPreserveTheGroupTotal) {
  Configure(48, "0.66");
  const auto plan = Allocate("100");
  ASSERT_TRUE(plan);
  EXPECT_EQ(detectedStepKw, D("0.66"));
  EXPECT_EQ(std::count(plan->targetsKw.begin(), plan->targetsKw.end(), D("1.98")), 40);
  EXPECT_EQ(std::count(plan->targetsKw.begin(), plan->targetsKw.end(), D("2.64")), 8);
}

// 验证：已达到最优精度时仍可依据步长判稳，切换至边界、额外修正或异常时清空旧值。
TEST_F(AgcStepAllocationTest, DetectionDoesNotRequireAChangeButRequiresEligibleTargets) {
  Configure();
  EXPECT_FALSE(Allocate("4"));
  EXPECT_EQ(detectedStepKw, D("1"));
  EXPECT_FALSE(Allocate("0"));
  EXPECT_FALSE(detectedStepKw);
  EXPECT_FALSE(Allocate("4.4"));
  EXPECT_EQ(detectedStepKw, D("1"));
  EXPECT_FALSE(Allocate("240"));
  EXPECT_FALSE(detectedStepKw);

  ASSERT_TRUE(Allocate("5"));
  auto output = AGC::ComputeControlOutput(config, input, AGVC::WeightedStrategy{});
  ASSERT_TRUE(output);
  output->memberTargetKw[0] = D("1.25000000000000000001");
  EXPECT_FALSE(AGC::AllocateWriteSteps(config, input, *output, points, 0, &detectedStepKw));
  EXPECT_FALSE(detectedStepKw);
  ASSERT_TRUE(Allocate("5"));
  points.back().stepKw = D("0.1");
  EXPECT_FALSE(Allocate("5"));
  EXPECT_FALSE(detectedStepKw);
}

// 验证：同余时仅调用方推进起点才轮换，单纯重算保持原分配。
TEST_F(AgcStepAllocationTest, TiesUseStableRotatingOrder) {
  Configure();
  const auto first = Allocate("5", 3);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->targetsKw, (std::vector{D("1"), D("1"), D("1"), D("2")}));
  const auto same = Allocate("5", 3);
  ASSERT_TRUE(same);
  EXPECT_EQ(same->targetsKw, first->targetsKw);
  const auto next = Allocate("5", first->nextIndex);
  ASSERT_TRUE(next);
  EXPECT_EQ(next->targetsKw, (std::vector{D("2"), D("1"), D("1"), D("1")}));
}

// 验证：余数优先于轮换次序，继承原有连续分配的权重差异。
TEST_F(AgcStepAllocationTest, LargestRemainderWins) {
  Configure();
  const int weights[] = {115, 240, 320, 125};
  for (int i = 0; i < 4; ++i) config.mutable_members(i)->set_weight(weights[i]);
  const auto plan = Allocate("8", 2);
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->targetsKw, (std::vector{D("1"), D("3"), D("3"), D("1")}));
}

// 验证：按实际写点偏移和有符号码换算相邻档位，不能按零起点取整。
TEST_F(AgcStepAllocationTest, SignedGridWithOffset) {
  Configure();
  for (auto &point : points) point = WritePointSpec{D("1"), D("0.25"), -32768, 32767};
  for (auto &member : *config.mutable_members()) member.set_min_kw(-60);
  const auto plan = Allocate("-6");
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->targetsKw, (std::vector{D("-0.75"), D("-1.75"), D("-1.75"), D("-1.75")}));
}

// 验证：误差必须严格缩小，半档两侧的最后一位十进制不能丢失。
TEST_F(AgcStepAllocationTest, ExactHalfStepOrNoImprovementKeepsLegacyValues) {
  Configure();
  EXPECT_FALSE(Allocate("0"));
  EXPECT_FALSE(Allocate("0.49999999999999999999"));
  EXPECT_FALSE(Allocate("0.5"));
  EXPECT_TRUE(Allocate("0.50000000000000000001"));
  EXPECT_FALSE(Allocate("4"));
  EXPECT_FALSE(Allocate("4.4"));
}

// 验证：满额、超限、无合法上档或原始码范围不足时不能越界优化。
TEST_F(AgcStepAllocationTest, CapacityAndCodeBoundsAreRespected) {
  Configure(4, "0.66");
  EXPECT_FALSE(Allocate("240"));
  EXPECT_FALSE(Allocate("241"));
  ASSERT_TRUE(Allocate("3.3"));
  for (auto &member : *config.mutable_members()) member.set_max_kw(1);
  EXPECT_FALSE(Allocate("3.3"));
  for (auto &member : *config.mutable_members()) member.clear_max_kw();
  for (auto &point : points) point.maxCode = 1;
  EXPECT_FALSE(Allocate("3.3"));
  EXPECT_FALSE(Allocate("4"));
}

// 验证：余数最大的设备没有合法上档时，改由可上调的下一台承担余量。
TEST_F(AgcStepAllocationTest, UnreachableUpperCodeIsNotSelected) {
  Configure();
  config.mutable_members(0)->set_max_kw(1.3);
  points[1].maxCode = 1;
  const auto plan = Allocate("5");
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->targetsKw, (std::vector{D("1"), D("1"), D("2"), D("1")}));
}

// 验证：缺测退出、检修、方向闭锁、步长冲突及无法换算均沿用原有分配。
TEST_F(AgcStepAllocationTest, UnsafeOrIncompleteGroupIsNotReallocated) {
  Configure();
  ASSERT_TRUE(Allocate("5"));
  input.memberAvailable = {true, false, true, true};
  EXPECT_FALSE(Allocate("5"));
  input.memberAvailable.clear();
  input.memberMaintenanceBlocked = {true, false, false, false};
  EXPECT_FALSE(Allocate("5"));
  input.memberMaintenanceBlocked.clear();
  input.memberDirectionConstraints.resize(4);
  input.memberDirectionConstraints[0].increaseBlocked = true;
  EXPECT_FALSE(Allocate("5"));
  input.memberDirectionConstraints.clear();
  points.back().stepKw = D("0.1");
  EXPECT_FALSE(Allocate("5"));
  points.back().stepKw = Decimal{};
  EXPECT_FALSE(Allocate("5"));
  points.back().stepKw = D("1");
  points.back().offsetKw = D("-9e99");
  EXPECT_FALSE(Allocate("5"));
  points.pop_back();
  EXPECT_FALSE(Allocate("5"));
}

}  // namespace
