#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "AGCControl.h"
#include "AGCPowerFeedback.hpp"
#include "mskdsp/AgvcControlMode.hpp"
#include "AGCGroupValidation.h"

namespace {

mskdsp::numeric::Decimal20 Decimal(std::string_view text) {
  auto value = mskdsp::numeric::Decimal20::Parse(text);
  EXPECT_TRUE(value.has_value());
  return value.value_or(mskdsp::numeric::Decimal20{});
}

mskdsp::numeric::Decimal20 Decimal(double value) {
  auto decimal = mskdsp::numeric::Decimal20::FromDouble(value);
  EXPECT_TRUE(decimal.has_value());
  return decimal.value_or(mskdsp::numeric::Decimal20{});
}

double Legacy(const mskdsp::numeric::Decimal20 &value) {
  return value.ToDouble().value_or(0.0);
}

AGCProto::GroupConfig MakeBaseConfig() {
  AGCProto::GroupConfig cfg;
  cfg.set_group_name("g-1");
  cfg.mutable_p_cmd()->mutable_signal()->set_tag("P_CMD");
  cfg.mutable_p_cmd()->mutable_signal()->set_unit("kW");
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  auto* outputs = cfg.mutable_outputs();
  outputs->mutable_p_total_meas()->set_tag("P_TOTAL_MEAS");
  outputs->mutable_p_total_meas()->set_unit("kW");
  outputs->mutable_p_total_target()->set_tag("P_TOTAL_TARGET");
  outputs->mutable_p_total_target()->set_unit("kW");
  outputs->mutable_p_total_error()->set_tag("P_TOTAL_ERROR");
  outputs->mutable_p_total_error()->set_unit("kW");

  auto* m1 = cfg.add_members();
  m1->set_member_name("m1");
  m1->set_controllable(true);
  m1->set_capacity_kw(100);
  m1->set_weight(1);
  m1->mutable_p_meas()->set_tag("M1_MEAS");
  m1->mutable_p_meas()->set_unit("kW");
  m1->mutable_p_set()->mutable_signal()->set_tag("M1_SET");
  m1->mutable_p_set()->mutable_signal()->set_unit("kW");
  m1->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  auto* m2 = cfg.add_members();
  m2->set_member_name("m2");
  m2->set_controllable(true);
  m2->set_capacity_kw(100);
  m2->set_weight(2);
  m2->mutable_p_meas()->set_tag("M2_MEAS");
  m2->mutable_p_meas()->set_unit("kW");
  m2->mutable_p_set()->mutable_signal()->set_tag("M2_SET");
  m2->mutable_p_set()->mutable_signal()->set_unit("kW");
  m2->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  return cfg;
}

AGCProto::GroupConfig MakeFourMemberConfig() {
  auto cfg = MakeBaseConfig();
  cfg.clear_members();
  constexpr const char *kMeasTags[] = {
      "INV1_P_MEAS", "INV2_P_MEAS", "INV3_P_MEAS", "INV4_P_MEAS"};
  constexpr const char *kSetTags[] = {
      "INV1_P_SET", "INV2_P_SET", "INV3_P_SET", "INV4_P_SET"};
  constexpr const char *kMemberNames[] = {"m1", "m2", "m3", "m4"};
  for (int index = 0; index < 4; ++index) {
    auto *member = cfg.add_members();
    member->set_member_name(kMemberNames[index]);
    member->set_controllable(true);
    member->set_capacity_kw(150.0);
    member->set_weight(1.0);
    member->mutable_p_meas()->set_tag(kMeasTags[index]);
    member->mutable_p_meas()->set_unit("kW");
    member->mutable_p_set()->mutable_signal()->set_tag(kSetTags[index]);
    member->mutable_p_set()->mutable_signal()->set_unit("kW");
    member->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  }
  return cfg;
}

AGC::ControlInput MakeBaseInput(double cmdRaw, const std::vector<double>& measRaw) {
  AGC::ControlInput input;
  input.hasCmdRaw = true;
  input.cmdRaw = Decimal(cmdRaw);
  input.hasMemberMeasRaw.assign(measRaw.size(), true);
  input.memberMeasRaw.reserve(measRaw.size());
  for (const auto value : measRaw) {
    input.memberMeasRaw.emplace_back(Decimal(value));
  }
  return input;
}
}  // 命名空间结束

// 验证：两路闭锁必须使用独立内部标签且保持 BOOL 恒等换算。
TEST(AgcControlTest, ExternalDirectionBlocksValidateOptionalSignalBindings) {
  auto cfg = MakeBaseConfig();
  auto *member = cfg.mutable_members(0);
  member->mutable_increase_block_input()->set_tag("BLOCK_UP");
  ASSERT_TRUE(AGC::ValidateGroupConfig(cfg).ok());
  auto *decrease = member->mutable_decrease_block_input();
  for (const auto *tag : {"", "BLOCK_UP", "M2_SET", "AGC减闭锁"}) {
    SCOPED_TRACE(tag);
    decrease->set_tag(tag);
    EXPECT_EQ(AGC::ValidateGroupConfig(cfg).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
  decrease->set_tag("BLOCK_DOWN");
  decrease->set_scale_decimal("-1");
  EXPECT_EQ(AGC::ValidateGroupConfig(cfg).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  decrease->set_scale_decimal("1");
  EXPECT_TRUE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：单向闭锁只限制禁止方向，差额由其他成员承担，并优先采用已发布绝对值。
TEST(AgcControlTest, ExternalDirectionBlocksOnlyRestrictTheirOwnDirection) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(1)->set_weight(1);
  auto input = MakeBaseInput(100, {30, 50});
  input.memberDirectionConstraints.resize(2);
  auto &constraint = input.memberDirectionConstraints[0];
  constraint.increaseBlocked = true;
  constraint.validMeasurementRaw = Decimal(30);
  const AGVC::WeightedStrategy strategy;
  auto result = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->memberTargetKw, (std::vector{Decimal(30), Decimal(70)}));

  constraint.increaseBlocked = false;
  constraint.decreaseBlocked = true;
  constraint.publishedTargetKw = Decimal(50);
  input.cmdRaw = Decimal(80);
  result = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->memberTargetKw, (std::vector{Decimal(50), Decimal(30)}));

  input.cmdRaw = Decimal(120);
  result = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->memberTargetKw, (std::vector{Decimal(60), Decimal(60)}));
}

// 验证：无边界时不写闭锁成员；有边界且双向闭锁时 PI 不能越过绝对设定边界。
TEST(AgcControlTest, ExternalDirectionBlocksRequireAnAnchorAndConstrainFeedbackCorrection) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(1)->set_weight(1);
  auto input = MakeBaseInput(80, {20, 40});
  input.memberDirectionConstraints.resize(2);
  auto &constraint = input.memberDirectionConstraints[0];
  constraint.increaseBlocked = true;
  constraint.decreaseBlocked = true;
  const AGVC::WeightedStrategy strategy;
  auto result = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->memberPublish[0]);
  EXPECT_TRUE(result->memberPublish[1]);
  EXPECT_EQ(result->memberTargetKw[1], Decimal(80));

  constraint.publishedTargetKw = Decimal(30);
  auto *profile = input.controlProfile.add_members();
  profile->set_member_name("m1");
  profile->set_up_p_gain(1);
  profile->set_up_i_gain(1);
  result = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->memberTargetKw, (std::vector{Decimal(30), Decimal(50)}));
  EXPECT_EQ(result->nextIntegralMemoryKw[0], Decimal(0));
}

// 验证：按已接受的总目标比较当前上下限，到限和越限置位，回到区间内立即解除。
TEST(AgcControlTest, DirectionBlocksFollowAcceptedTotalWithoutLatching) {
  AGC::DefaultPointOutput limits;
  limits.dynamicUpperKw = Decimal(3180);
  for (const auto target : {3180, 3200}) {
    const auto output = AGC::ComputeDirectionBlockOutput(Decimal(target), limits);
    EXPECT_TRUE(output.increaseBlocked);
    EXPECT_FALSE(output.decreaseBlocked);
    EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
  }
  const auto inside = AGC::ComputeDirectionBlockOutput(Decimal(3000), limits);
  EXPECT_FALSE(inside.increaseBlocked);
  EXPECT_FALSE(inside.decreaseBlocked);
  EXPECT_EQ(inside.quality, DataCenterProto::QUALITY_GOOD);
  for (const auto target : {0, -1}) {
    const auto output = AGC::ComputeDirectionBlockOutput(Decimal(target), limits);
    EXPECT_FALSE(output.increaseBlocked);
    EXPECT_TRUE(output.decreaseBlocked);
    EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
  }
}

// 验证：固定出力同时平移上下限，目标不变时仍可触发和解除两个方向的闭锁。
TEST(AgcControlTest, DirectionBlocksUseDynamicBoundsIncludingFixedPower) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(1)->set_controllable(false);
  auto input = MakeBaseInput(100, {10, 0});
  const auto blocks = [&] {
    return AGC::ComputeDirectionBlockOutput(Decimal(100), AGC::ComputeDefaultPointOutput(cfg, input));
  };
  EXPECT_TRUE(blocks().increaseBlocked);
  input.memberMeasRaw[1] = Decimal(50);
  EXPECT_FALSE(blocks().increaseBlocked);
  EXPECT_FALSE(blocks().decreaseBlocked);
  input.memberMeasRaw[1] = Decimal(100);
  EXPECT_TRUE(blocks().decreaseBlocked);
  input.memberMeasRaw[1] = Decimal(50);
  EXPECT_FALSE(blocks().decreaseBlocked);
}

// 验证：未接受指令与有效零目标有别，固定出力缺测时状态未知，恢复后重新判断。
TEST(AgcControlTest, DirectionBlocksNeedAcceptedTargetAndValidLimits) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(1)->set_controllable(false);
  auto input = MakeBaseInput(0, {10, 0});
  const auto limits = AGC::ComputeDefaultPointOutput(cfg, input);
  auto output = AGC::ComputeDirectionBlockOutput(std::nullopt, limits);
  EXPECT_FALSE(output.increaseBlocked);
  EXPECT_FALSE(output.decreaseBlocked);
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_BAD);

  input.hasMemberMeasRaw[1] = false;
  output = AGC::ComputeDirectionBlockOutput(Decimal(0), AGC::ComputeDefaultPointOutput(cfg, input));
  EXPECT_FALSE(output.increaseBlocked);
  EXPECT_FALSE(output.decreaseBlocked);
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_BAD);
  output = AGC::ComputeDirectionBlockOutput(Decimal(0), limits);
  EXPECT_TRUE(output.decreaseBlocked);
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
}

// 验证：全部成员退出后上下限同为零，按原总目标分别比较，未知目标不能当成零。
TEST(AgcControlTest, DirectionBlocksCompareBothBoundsWhenAllMembersWithdraw) {
  auto input = MakeBaseInput(0, {30, 40});
  input.memberAvailable = {false, false};
  const auto limits = AGC::ComputeDefaultPointOutput(MakeBaseConfig(), input);
  ASSERT_TRUE(limits.dynamicLowerKw.IsZero());
  ASSERT_TRUE(limits.dynamicUpperKw.IsZero());
  EXPECT_EQ(AGC::ComputeDirectionBlockOutput(std::nullopt, limits).quality, DataCenterProto::QUALITY_BAD);
  const auto positive = AGC::ComputeDirectionBlockOutput(Decimal(60), limits);
  EXPECT_TRUE(positive.increaseBlocked);
  EXPECT_FALSE(positive.decreaseBlocked);
  const auto zero = AGC::ComputeDirectionBlockOutput(Decimal(0), limits);
  EXPECT_TRUE(zero.increaseBlocked);
  EXPECT_TRUE(zero.decreaseBlocked);
  EXPECT_EQ(zero.quality, DataCenterProto::QUALITY_GOOD);
}

// 验证：容量和非零最大出力共同限制上限，目标与重合的上下限相等时同时闭锁。
TEST(AgcControlTest, DirectionBlocksUseEffectiveCapacityAndConfiguredMaximum) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members()->RemoveLast();
  const auto blocks = [&](double target) {
    return AGC::ComputeDirectionBlockOutput(Decimal(target), AGC::ComputeDefaultPointOutput(cfg, {}));
  };
  cfg.mutable_members(0)->set_max_kw(150);
  EXPECT_TRUE(blocks(100).increaseBlocked);
  cfg.mutable_members(0)->set_max_kw(80);
  EXPECT_FALSE(blocks(79).increaseBlocked);
  EXPECT_TRUE(blocks(80).increaseBlocked);
  cfg.mutable_members(0)->set_min_kw(80);
  const auto output = blocks(80);
  EXPECT_TRUE(output.increaseBlocked);
  EXPECT_TRUE(output.decreaseBlocked);
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
}

// 验证：Decimal20 上下限文本优先，精确区分边界两侧一个最小小数位，支持负下限。
TEST(AgcControlTest, DirectionBlocksPreserveDecimalBoundariesAndNegativeMinimum) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members()->RemoveLast();
  auto *member = cfg.mutable_members(0);
  member->set_capacity_kw_decimal("0.30000000000000000001");
  member->set_min_kw_decimal("-0.10000000000000000001");
  const auto limits = AGC::ComputeDefaultPointOutput(cfg, {});
  EXPECT_FALSE(AGC::ComputeDirectionBlockOutput(Decimal("0.30000000000000000000"), limits).increaseBlocked);
  EXPECT_TRUE(AGC::ComputeDirectionBlockOutput(Decimal("0.30000000000000000001"), limits).increaseBlocked);
  EXPECT_FALSE(AGC::ComputeDirectionBlockOutput(Decimal("-0.10000000000000000000"), limits).decreaseBlocked);
  EXPECT_TRUE(AGC::ComputeDirectionBlockOutput(Decimal("-0.10000000000000000001"), limits).decreaseBlocked);
}

// 验证：DELTA 输出为零时仍按解析后的绝对目标判定闭锁，不把零增量误认为下限。
TEST(AgcControlTest, DirectionBlocksUseAbsoluteTargetForDeltaOutputs) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members()->RemoveLast();
  auto *set = cfg.mutable_members(0)->mutable_p_set();
  set->set_mode(AGCProto::VALUE_MODE_DELTA);
  set->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  auto input = MakeBaseInput(0, {100});
  input.enableFeedbackCorrection = false;
  AGVC::WeightedStrategy strategy;
  const auto control = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(control.has_value());
  ASSERT_EQ(control->memberTargetKw.size(), 1u);
  EXPECT_TRUE(control->memberPublishKw[0].IsZero());
  EXPECT_EQ(control->desiredTotalKw, Decimal(100));
  const auto output = AGC::ComputeDirectionBlockOutput(control->desiredTotalKw, AGC::ComputeDefaultPointOutput(cfg, input));
  EXPECT_TRUE(output.increaseBlocked);
  EXPECT_FALSE(output.decreaseBlocked);
}

// 验证：AGC 从十进制文本读取倍率、偏移、容量和权重，并在真实控制计算中保持 20 位小数语义。
TEST(AgcControlTest, DecimalConfigurationAndInputsRemainExactThroughAllocation) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_p_cmd()->mutable_signal()->set_scale_decimal("0.1");
  cfg.mutable_p_cmd()->mutable_signal()->set_offset_decimal("0.2");
  cfg.mutable_members(0)->set_capacity_kw_decimal("1");
  cfg.mutable_members(0)->set_weight_decimal("1");
  cfg.mutable_members(0)->mutable_p_meas()->set_scale_decimal("0.1");
  cfg.mutable_members(1)->set_capacity_kw_decimal("1");
  cfg.mutable_members(1)->set_weight_decimal("2");
  cfg.mutable_members(1)->mutable_p_meas()->set_scale_decimal("0.1");

  AGC::ControlInput input;
  input.hasCmdRaw = true;
  input.cmdRaw = Decimal("1");
  input.hasMemberMeasRaw = {true, true};
  input.memberMeasRaw = {Decimal("1"), Decimal("2")};

  AGVC::WeightedStrategy strategy;
  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->totalMeasKw.ToFixedString(), "0.30000000000000000000");
  EXPECT_EQ(out->desiredTotalKw.ToFixedString(), "0.30000000000000000000");
  ASSERT_EQ(out->memberTargetKw.size(), 2u);
  EXPECT_EQ(out->memberTargetKw[0].ToFixedString(), "0.10000000000000000000");
  EXPECT_EQ(out->memberTargetKw[1].ToFixedString(), "0.20000000000000000000");
  EXPECT_TRUE(out->unallocatedKw.IsZero());
}

// 验证：AGC 的比例积分参数、积分记忆和偏置优先使用十进制文本，计算结果不经过 double 中转。
TEST(AgcControlTest, DecimalFeedbackProfileRemainsExact) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_weight_decimal("1");
  cfg.mutable_members(1)->set_weight_decimal("1");
  AGC::ControlInput input;
  input.hasCmdRaw = true;
  input.cmdRaw = Decimal("0.2");
  input.hasMemberMeasRaw = {true, true};
  input.memberMeasRaw = {Decimal("0"), Decimal("0.1")};
  auto *profile = input.controlProfile.add_members();
  profile->set_member_name("m1");
  profile->set_up_p_gain_decimal("0.1");
  profile->set_up_i_gain_decimal("0.1");
  profile->set_up_bias_kw_decimal("0.01");
  profile->set_integral_limit_kw_decimal("1");

  AGVC::WeightedStrategy strategy;
  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->nextIntegralMemoryKw[0].ToFixedString(), "0.10000000000000000000");
  EXPECT_EQ(out->memberTargetKw[0].ToFixedString(), "0.13000000000000000000");
}

// 验证：非空但非法的十进制配置不会回退旧 double，而是被严格拒绝。
TEST(AgcControlTest, InvalidDecimalConfigurationDoesNotFallBackToLegacyDouble) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_capacity_kw_decimal("1.2.3");
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());

  cfg.mutable_members(0)->set_capacity_kw_decimal("100");
  cfg.mutable_p_cmd()->mutable_signal()->set_scale_decimal("nan");
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：成员最小出力不能超过由 capacity_kw 和 max_kw 共同确定的有效上限。
TEST(AgcControlTest, MinimumAboveEffectiveCapacityLimitIsRejected) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_capacity_kw_decimal("100");
  cfg.mutable_members(0)->set_min_kw_decimal("100.00000000000000000001");
  cfg.mutable_members(0)->set_max_kw_decimal("0");

  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());

  cfg.mutable_members(0)->set_min_kw_decimal("150");
  cfg.mutable_members(0)->set_max_kw_decimal("200");
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：可控成员的有效分配权重之和溢出 Decimal20 时在配置阶段拒绝。
TEST(AgcControlTest, AllocationWeightSumOverflowIsRejected) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_weight_decimal("9e99");
  cfg.mutable_members(1)->set_weight_decimal("9e99");

  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：绝对总设定按权重分配，并输出派生点与成员设定。
TEST(AgcControlTest, AbsoluteCommandAllocatesByWeight) {
  auto cfg = MakeBaseConfig();
  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(60.0, {10.0, 20.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->totalMeasKw), 30.0, 1e-6);
  EXPECT_NEAR(Legacy(out->desiredTotalKw), 60.0, 1e-6);
  EXPECT_NEAR(Legacy(out->actualTargetKw), 60.0, 1e-6);
  ASSERT_EQ(out->memberTargetKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberTargetKw[0]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 40.0, 1e-6);
  EXPECT_TRUE(out->publishTotalMeas);
  EXPECT_TRUE(out->publishTotalTarget);
  EXPECT_TRUE(out->publishTotalError);
  ASSERT_EQ(out->memberPublishKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberPublishKw[0]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberPublishKw[1]), 40.0, 1e-6);
  EXPECT_TRUE(out->hasLastDesiredTotalKw);
  EXPECT_NEAR(Legacy(out->nextLastDesiredTotalKw), 60.0, 1e-6);
}

// 验证：固定参数按成员独立生效，积分记忆在控制计算后更新。
TEST(AgcControlTest, MemberControlProfileAppliesIndependentFeedbackCorrection) {
  auto cfg = MakeBaseConfig();
  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(60.0, {10.0, 20.0});
  auto *profile = input.controlProfile.mutable_members()->Add();
  profile->set_member_name("m1");
  profile->set_up_p_gain(0.5);
  profile->set_up_i_gain(0.1);
  profile->set_integral_limit_kw(100.0);
  input.controlPeriodSeconds = 1.0;

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->memberTargetKw[0]), 26.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 40.0, 1e-6);
  EXPECT_NEAR(Legacy(out->nextIntegralMemoryKw[0]), 10.0, 1e-6);
}

// 验证：负功率成员经比例积分修正后仍受负数 max_kw 上限约束。
TEST(AgcControlTest, NegativeMemberMaximumStillClampsFeedbackCorrection) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_min_kw_decimal("-100");
  cfg.mutable_members(0)->set_max_kw_decimal("-10");
  cfg.mutable_members(1)->set_controllable(false);

  AGC::ControlInput input;
  input.hasCmdRaw = true;
  input.cmdRaw = Decimal("-50");
  input.hasMemberMeasRaw = {true, true};
  input.memberMeasRaw = {Decimal("-100"), Decimal("0")};
  auto *profile = input.controlProfile.add_members();
  profile->set_member_name("m1");
  profile->set_up_p_gain_decimal("1");

  AGVC::WeightedStrategy strategy;
  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->memberTargetKw[0].ToFixedString(),
            "-10.00000000000000000000");
}

// 验证：周期分配模式完全跳过比例积分修正，仅按基础策略分配。
TEST(AgcControlTest, PeriodicAllocationModeDisablesFeedbackCorrection) {
  auto cfg = MakeBaseConfig();
  cfg.set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  cfg.set_calculation_execution_period_seconds(1.0);
  cfg.set_command_control_period_seconds(4.0);
  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(60.0, {10.0, 20.0});
  input.enableFeedbackCorrection = false;
  auto *profile = input.controlProfile.mutable_members()->Add();
  profile->set_member_name("m1");
  profile->set_up_p_gain(10.0);
  profile->set_up_i_gain(10.0);
  input.integralMemoryKw = {Decimal("100"), Decimal("0")};

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->memberTargetKw[0]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 40.0, 1e-6);
  EXPECT_NEAR(Legacy(out->nextIntegralMemoryKw[0]), 100.0, 1e-6);
}

// 验证：按实测分摊减量，先到下限的成员不再承担减量，同一命令的实测回填不使设点回摆。
TEST(AgcControlTest, PeriodicReductionRedistributesUntilAllMembersReachMinimum) {
  auto cfg = MakeBaseConfig();
  cfg.set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  cfg.mutable_members(0)->set_capacity_kw(20);
  cfg.mutable_members(0)->set_weight(20);
  cfg.mutable_members(1)->set_capacity_kw(100);
  cfg.mutable_members(1)->set_weight(100);
  for (auto &member : *cfg.mutable_members()) member.set_min_kw(10);
  AGVC::WeightedStrategy strategy;

  auto input = MakeBaseInput(48, {20, 100});
  input.enableFeedbackCorrection = false;
  input.memberMeasurementGood = {true, true};
  const auto first = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(first->periodicReductionBaselineKw.has_value());
  const std::vector<AGC::Decimal> firstTargets{Decimal(10), Decimal(38)};
  EXPECT_EQ(first->memberTargetKw, firstTargets);
  EXPECT_TRUE(first->unallocatedKw.IsZero());
  const auto limits = AGC::ComputeDefaultPointOutput(cfg, input);
  EXPECT_FALSE(AGC::ComputeDirectionBlockOutput(first->desiredTotalKw, limits).decreaseBlocked);

  input.periodicReductionBaselineKw = first->periodicReductionBaselineKw;
  // 两台成员不同步回填，先检查 B 跟进时，再检查两台都跟进后。
  input.memberMeasRaw = {Decimal(20), Decimal(38)};
  const auto partialFeedback = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(partialFeedback.has_value());
  EXPECT_EQ(partialFeedback->memberTargetKw, firstTargets);
  input.memberMeasRaw[0] = Decimal(10);
  const auto fullFeedback = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(fullFeedback.has_value());
  EXPECT_EQ(fullFeedback->memberTargetKw, firstTargets);

  input.periodicReductionBaselineKw.reset();
  input.cmdRaw = Decimal(42);
  const auto second = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(second.has_value());
  const std::vector<AGC::Decimal> secondTargets{Decimal(10), Decimal(32)};
  EXPECT_EQ(second->memberTargetKw, secondTargets);
  EXPECT_FALSE(AGC::ComputeDirectionBlockOutput(second->desiredTotalKw, limits).decreaseBlocked);

  input.memberMeasRaw = secondTargets;
  input.cmdRaw = Decimal(20);
  const auto minimum = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(minimum.has_value());
  const std::vector<AGC::Decimal> minimumTargets{Decimal(10), Decimal(10)};
  EXPECT_EQ(minimum->memberTargetKw, minimumTargets);
  EXPECT_TRUE(AGC::ComputeDirectionBlockOutput(minimum->desiredTotalKw, limits).decreaseBlocked);

  input.memberMeasRaw = minimumTargets;
  input.cmdRaw = Decimal(56);
  const auto increase = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(increase.has_value());
  const std::vector<AGC::Decimal> increaseTargets{Decimal(16), Decimal(40)};
  EXPECT_EQ(increase->memberTargetKw, increaseTargets);
  EXPECT_FALSE(AGC::ComputeDirectionBlockOutput(increase->desiredTotalKw, limits).decreaseBlocked);
}

// 验证：汇总固定使用 120 秒，调节证据仍限 30 秒，两者都尊重更短的成员有效期。
TEST(AgcControlTest, RollingTotalDoesNotExtendControlEvidence) {
  constexpr int64_t now = 200000;
  EXPECT_TRUE(AGC::FreshPowerTotalSample(now - 119999, now));
  EXPECT_FALSE(AGC::FreshPowerTotalSample(now - 120000, now));
  EXPECT_FALSE(AGC::FreshPowerTotalSample(now - 120000, now, 300000));
  EXPECT_FALSE(AGC::FreshPowerTotalSample(0, now));
  EXPECT_FALSE(AGC::FreshPowerTotalSample(now + 1, now));
  EXPECT_TRUE(AGC::FreshPowerSample(now - 29999, now));
  EXPECT_FALSE(AGC::FreshPowerSample(now - 30000, now, 120000));
  EXPECT_TRUE(AGC::FreshPowerTotalSample(now - 999, now, 1000));
  EXPECT_FALSE(AGC::FreshPowerTotalSample(now - 1000, now, 1000));
  EXPECT_FALSE(AGC::FreshPowerSample(now - 1000, now, 1000));
}

// 验证：写后同值只认时标递增的真实样本，旧命令、旧路由、快照和异常数据不推进本轮。
TEST(AgcControlTest, FreshFeedbackRequiresCurrentTokenAndMonotonicSourceTime) {
  AGC::PowerObservation observation;
  observation.token = "round-2";
  observation.sentAtMs = 1000;
  DataCenterProto::PointUpdate sample;
  sample.set_dst_conn_id(5);
  sample.set_dst_tag("P");
  sample.set_src_conn_id(7);
  sample.set_src_tag("meter");
  sample.set_quality(DataCenterProto::QUALITY_GOOD);
  sample.mutable_value()->set_double_value(25);
  sample.set_ts_ms(1001);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  auto *feedback = sample.mutable_agc_feedback();
  feedback->set_token("round-1");
  feedback->set_group_conn_id(5);
  feedback->set_measurement_tag("P");
  feedback->set_route_revision(3);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  feedback->set_token("round-2");
  feedback->set_group_conn_id(6);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  feedback->set_group_conn_id(5);
  feedback->set_measurement_tag("another");
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  feedback->set_measurement_tag("P");
  sample.set_ts_ms(999);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  sample.set_ts_ms(1001);
  sample.set_quality_flags(DataCenterProto::QUALITY_FLAG_INVALID);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  sample.clear_quality_flags();
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(25), 1010));
  EXPECT_FALSE(observation.stationary);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  sample.set_ts_ms(1002);
  feedback->set_route_revision(4);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(25), 1010));
  feedback->set_route_revision(3);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(25), 1010));
  EXPECT_TRUE(observation.stationary);
  sample.set_ts_ms(1003);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(26), 1010));
  EXPECT_FALSE(observation.stationary);
  // 指令发出超过 30 秒仍可接收新样本，但已满 30 秒的实测不能计入或参与判稳。
  sample.set_ts_ms(1004);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(26), 31004));
  sample.set_ts_ms(31004);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(26), 31004));
  EXPECT_FALSE(observation.stationary);
  sample.set_ts_ms(32004);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(26), 32004, 1000));
  EXPECT_FALSE(observation.stationary);
  sample.set_ts_ms(32005);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(26), 32005, 1000));
  EXPECT_TRUE(observation.stationary);
  // 收到新样本不续期，本轮标识在成员发布满 60 秒时失效。
  sample.set_ts_ms(60999);
  ASSERT_TRUE(observation.Accept(sample, 5, Decimal(26), 60999));
  sample.set_ts_ms(61000);
  EXPECT_FALSE(observation.Accept(sample, 5, Decimal(26), 61000));
  EXPECT_EQ(observation.observedAtMs, 60999);
}

// 验证：本轮未改写的成员在观察后半段仍可提供新实测，过期的上一笔不能证明出力稳定。
TEST(AgcControlTest, UnchangedMemberRequiresFreshSamplesDuringExtendedObservation) {
  AGC::PowerObservation member;
  member.originalKw = Decimal(25);
  member.sentAtMs = 1000;
  ASSERT_TRUE(member.ObserveUnchanged(Decimal(20), 1001, 1001));
  ASSERT_TRUE(member.ObserveUnchanged(Decimal(20), 31001, 31001));
  EXPECT_FALSE(member.stationary);
  ASSERT_TRUE(member.ObserveUnchanged(Decimal(20), 31002, 31002));
  EXPECT_TRUE(member.stationary);
  EXPECT_FALSE(member.ObserveUnchanged(Decimal(20), 61000, 61000));
}

// 验证：150 台实测短缺 75 kW 时，不依据额定容量或仍在变化的样本盲目追加，只使用新鲜实测余量。
TEST(AgcControlTest, GroupShortfallRequiresSettledFeedbackAndProvenHeadroom) {
  auto cfg = MakeBaseConfig();
  const auto prototype = cfg.members(0);
  cfg.clear_members();
  auto input = MakeBaseInput(7500, std::vector<double>(150, 50));
  input.memberMeasurementGood.assign(150, true);
  AGC::PowerFeedbackRound round;
  round.desiredTotalKw = Decimal(7500);
  round.members.resize(150);
  std::vector<AGC::Decimal> targets(150, Decimal(50));
  for (size_t i = 0; i < targets.size(); ++i) {
    auto *member = cfg.add_members();
    *member = prototype;
    member->set_member_name("inv-" + std::to_string(i));
    if (i >= 145) input.memberMeasRaw[i] = Decimal(35);
    auto &sample = round.members[i];
    sample.token = "member-" + std::to_string(i);
    sample.originalKw = targets[i];
    sample.observedKw = input.memberMeasRaw[i];
    sample.observedAtMs = 40001;
    sample.stationary = true;
  }
  AGVC::WeightedStrategy strategy;
  auto plan = [&] {
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(7425), 40002, strategy);
  };
  EXPECT_FALSE(plan());
  for (size_t i = 0; i < 5; ++i) {
    round.members[i].beforeKw = Decimal(65);
    round.members[i].beforeAtMs = 1;
  }
  EXPECT_FALSE(plan());
  for (size_t i = 0; i < 5; ++i) round.members[i].beforeAtMs = 39000;
  for (int i = 0; i < 5; ++i) cfg.mutable_members(i)->set_measurement_validity_ms(1000);
  EXPECT_FALSE(plan());
  for (int i = 0; i < 5; ++i) cfg.mutable_members(i)->set_measurement_validity_ms(0);
  round.members.back().stationary = false;
  EXPECT_FALSE(plan());
  round.members.back().stationary = true;
  round.members.back().observedAtMs = 0;
  EXPECT_FALSE(plan());
  round.members.back().observedAtMs = 40001;
  // 未变更的成员不期待写后标识，但必须在本轮有新实测，且不能把它当作补偿候选。
  auto &unchanged = round.members.front();
  unchanged.token.clear();
  unchanged.sentAtMs = 40000;
  unchanged.observedAtMs = 0;
  EXPECT_FALSE(plan());
  EXPECT_FALSE(unchanged.ObserveUnchanged(Decimal(50), 39999, 40002));
  EXPECT_TRUE(unchanged.ObserveUnchanged(Decimal(50), 40001, 40002));
  const auto partial = plan();
  ASSERT_TRUE(partial);
  EXPECT_FALSE(partial->publish.front());
  EXPECT_EQ(partial->targetsKw[1], Decimal(65));
  unchanged.token = "member-0";
  unchanged.stationary = true;
  const auto correction = plan();
  ASSERT_TRUE(correction);
  for (size_t i = 0; i < targets.size(); ++i) {
    EXPECT_EQ(correction->publish[i], i < 5);
    EXPECT_EQ(correction->targetsKw[i], Decimal(i < 5 ? 65 : 50));
  }
  targets = correction->targetsKw;
  round.adjustmentUsed = true;
  EXPECT_FALSE(plan());
  // 原先落后成员恢复时，即使补偿成员尚未回填，也要及时撤回临时补偿。
  for (size_t i = 145; i < 150; ++i) input.memberMeasRaw[i] = Decimal(50);
  const auto restore = AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(7500), 40003, strategy);
  ASSERT_TRUE(restore);
  EXPECT_EQ(restore->targetsKw, std::vector<AGC::Decimal>(150, Decimal(50)));
  // 超时后无任何生效证据时结束本轮，只有确认生效的临时调节量允许按新实测撤回。
  round.outstanding = true;
  EXPECT_FALSE(round.HasConfirmedAdjustment());
  round.members.front().adjustmentConfirmed = true;
  EXPECT_TRUE(round.HasConfirmedAdjustment());
  round.closed = true;
  EXPECT_FALSE(AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(7500), 40004, strategy));
  input.memberMeasRaw.front() = Decimal(65);
  const auto confirmed = AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(7515), 40005, strategy);
  ASSERT_TRUE(confirmed);
  EXPECT_EQ(confirmed->targetsKw.front(), Decimal(50));
  EXPECT_EQ(confirmed->targetsKw[1], Decimal(65));
}

// 验证：已识别的整组写点需两笔同档、波动不超过十分之一档的关联实测；近稳补偿只下一次整档。
TEST(AgcControlTest, DetectedGridNeedsTwoFreshTaggedSamplesAndLimitsNearSteadyAdjustment) {
  auto cfg = MakeFourMemberConfig();
  cfg.set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
  auto input = MakeBaseInput(18.48, {0, 0, 0, 0});
  input.memberMeasurementGood.assign(4, true);
  AGC::PowerFeedbackRound round;
  round.writePointRevision = 3;
  round.detectedStepKw = Decimal("0.66");
  round.desiredTotalKw = Decimal("18.48");
  round.members.resize(4);
  round.published = 4;
  const std::vector<AGC::Decimal> targets(4, Decimal("4.62"));
  const auto reply = [&](int index, std::string_view reading, int64_t time) {
    auto &sample = round.members[index];
    DataCenterProto::PointUpdate update;
    update.set_dst_conn_id(1);
    update.set_dst_tag(cfg.members(index).p_meas().tag());
    update.set_src_conn_id(10 + index);
    update.set_src_tag("P");
    update.set_quality(DataCenterProto::QUALITY_GOOD);
    update.set_ts_ms(time);
    auto *feedback = update.mutable_agc_feedback();
    feedback->set_token(sample.token);
    feedback->set_group_conn_id(1);
    feedback->set_measurement_tag(update.dst_tag());
    feedback->set_route_revision(2);
    auto *grid = feedback->mutable_write_grid();
    grid->set_step_decimal("0.66");
    grid->set_setpoint_decimal("4.62");
    grid->set_increase_steps(65528);
    grid->set_decrease_steps(7);
    input.memberMeasRaw[index] = Decimal(reading);
    const bool first = sample.observedAtMs == 0;
    ASSERT_TRUE(sample.Accept(update, 1, input.memberMeasRaw[index], time));
    sample.RecordWriteGrid(*feedback, targets[index]);
    if (first) ++round.received;
  };
  const auto plan = [&] {
    const auto total = AGC::MeasureGroupPowerKw(cfg, input);
    EXPECT_TRUE(total);
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, total.value_or(AGC::Decimal{}), 2000,
                                    AGVC::WeightedStrategy{});
  };
  for (int i = 0; i < 4; ++i) {
    auto &sample = round.members[i];
    sample.token = std::to_string(i);
    sample.sentAtMs = 1000;
    sample.sourceConnId = 10 + i;
    sample.sourceTag = "P";
    sample.originalKw = targets[i];
    sample.beforeAtMs = 900;
    sample.beforeKw = Decimal(i == 0 ? "10" : "4");
    reply(i, i == 0 ? "4.74" : "4.32", 1100);
  }
  EXPECT_FALSE(plan());
  for (int i = 1; i < 4; ++i) reply(i, "4.31", 1200);
  reply(0, "4.66", 1200);  // 波动超过十分之一档，继续观察。
  EXPECT_FALSE(plan());
  reply(0, "4.72", 1300);
  const auto steady = round;
  const auto correction = plan();
  ASSERT_TRUE(correction);
  EXPECT_EQ(correction->targetsKw[0], Decimal("5.28"));
  EXPECT_EQ(std::ranges::count(correction->publish, true), 1);
  // 原分配已经最优时仍按连续值发布，回读对照本轮真实编码值。
  const std::vector<AGC::Decimal> unrounded(4, Decimal("4.625"));
  for (auto &sample : round.members) sample.originalKw = unrounded.front();
  round.desiredTotalKw = Decimal("18.5");
  const auto rounded = AGC::PlanPowerAdjustment(cfg, input, round, unrounded, *AGC::MeasureGroupPowerKw(cfg, input),
                                                2000, AGVC::WeightedStrategy{});
  ASSERT_TRUE(rounded);
  EXPECT_EQ(rounded->targetsKw[0], Decimal("5.28"));
  round = steady;
  round.writePointRevision = 0;
  EXPECT_FALSE(plan());
  round = steady;
  round.detectedStepKw.reset();
  EXPECT_FALSE(plan());
  round = steady;
  round.members[1].writeGrid->stepKw = Decimal("0.6");
  EXPECT_FALSE(plan());
  round = steady;
  round.members[1].invalidWriteGrid = true;
  EXPECT_FALSE(plan());
  round = steady;
  round.members[1].token.clear();
  EXPECT_FALSE(plan());
  round = steady;
  --round.received;
  EXPECT_FALSE(plan());
  round = steady;
  round.members[0].beforeAtMs = 0;
  EXPECT_FALSE(plan());
  round = steady;
  input.memberMeasurementGood[2] = false;
  EXPECT_FALSE(plan());
  input.memberMeasurementGood[2] = true;
  cfg.mutable_members(1)->set_measurement_validity_ms(900);  // 前一笔已过期。
  EXPECT_FALSE(plan());
  cfg.mutable_members(1)->set_measurement_validity_ms(0);
  input.memberDirectionConstraints.resize(4);
  input.memberDirectionConstraints[0].increaseBlocked = true;
  EXPECT_FALSE(plan());
  input.memberDirectionConstraints.clear();
  round.members[0].interrupted = true;
  reply(0, "4.72", 1400);
  EXPECT_FALSE(plan());
  reply(0, "4.73", 1500);
  EXPECT_TRUE(plan());
  reply(1, "4.29", 1400);  // 位于两档中点，不能确认近稳。
  EXPECT_FALSE(plan());
  reply(1, "4.31", 1500);
  EXPECT_FALSE(plan());
  reply(1, "4.32", 1600);
  EXPECT_TRUE(plan());
  round.desiredTotalKw = Decimal("18.32");  // 总实测 17.67，差 0.65，不够一档。
  EXPECT_FALSE(plan());
  round.desiredTotalKw = Decimal("18.33");
  EXPECT_TRUE(plan());
  round.desiredTotalKw = Decimal("19.32");
  const auto bounded = plan();
  ASSERT_TRUE(bounded);
  EXPECT_EQ(bounded->targetsKw, correction->targetsKw);
  // 降功率时，即使静差足够大，回读证明的可降余量不满一档也不能写。
  round.desiredTotalKw = Decimal("16.5");
  EXPECT_FALSE(plan());
  round.members[1].beforeKw = Decimal("3");
  const auto reduce = plan();
  ASSERT_TRUE(reduce);
  EXPECT_EQ(reduce->targetsKw[1], Decimal("3.96"));
  EXPECT_EQ(std::ranges::count(reduce->publish, true), 1);
}

// 验证：近稳补偿后的原偏差不能算作补偿效果；回撤保留首次编码，且不重复消耗同一笔实测。
TEST(AgcControlTest, NearSteadyWithdrawalUsesOriginalMeasurementAndRestoresEncodedTarget) {
  auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(9.24, {0, 0});
  input.memberMeasurementGood = {true, true};
  input.memberMeasRaw = {Decimal("4.73"), Decimal("4.53")};
  AGC::PowerFeedbackRound round;
  round.desiredTotalKw = Decimal("9.24");
  round.members.resize(2);
  round.adjustmentUsed = true;
  round.outstanding = true;
  for (auto &member : round.members) {
    member.token = "active";
    member.originalKw = Decimal("4.62");
    member.writeGrid = AGC::PowerWriteGrid{Decimal("0.66"), Decimal("4.62"), 65528, 7};
  }
  auto &sample = round.members.front();
  sample.firstAdjustedKw = Decimal("5.28");
  sample.adjustmentBaselineKw = Decimal("4.45");
  EXPECT_FALSE(sample.ConfirmsAdjustment(*sample.firstAdjustedKw, Decimal("4.60")));
  sample.adjustmentBaselineKw = Decimal("4.73");
  EXPECT_FALSE(sample.ConfirmsAdjustment(*sample.firstAdjustedKw, Decimal("4.73")));
  EXPECT_FALSE(sample.ConfirmsAdjustment(*sample.firstAdjustedKw, Decimal("4.75")));
  EXPECT_TRUE(sample.ConfirmsAdjustment(*sample.firstAdjustedKw, Decimal("5.28")));
  std::vector<AGC::Decimal> targets{*sample.firstAdjustedKw, Decimal("4.62")};
  const auto plan = [&] {
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal("9.26"), 2000, AGVC::WeightedStrategy{});
  };
  const auto withdraw = plan();
  ASSERT_TRUE(withdraw);
  EXPECT_EQ(withdraw->targetsKw[0], Decimal("4.62"));
  EXPECT_FALSE(withdraw->publish[1]);
  targets = withdraw->targetsKw;
  EXPECT_FALSE(plan());
}

// 验证：五台受限后每恢复一台只撤回 29 笔，实测未回填时不重复撤回，最后回到原设点。
TEST(AgcControlTest, QuantizedRecoverySubtractsOnlyNewPowerIncludingPendingWithdrawals) {
  auto cfg = MakeBaseConfig();
  const auto prototype = cfg.members(0);
  cfg.clear_members();
  auto input = MakeBaseInput(6000, std::vector<double>(150, 40));
  input.memberMeasurementGood.assign(150, true);
  AGC::PowerFeedbackRound round;
  round.desiredTotalKw = Decimal(6000);
  round.members.resize(150);
  std::vector<AGC::Decimal> targets(150, Decimal(40));
  for (size_t i = 0; i < targets.size(); ++i) {
    *cfg.add_members() = prototype;
    cfg.mutable_members(static_cast<int>(i))->set_member_name("inv-" + std::to_string(i));
    if (i >= 145) input.memberMeasRaw[i] = Decimal("37.1");
    auto &sample = round.members[i];
    sample.token = std::to_string(i);
    sample.originalKw = targets[i];
    sample.beforeKw = Decimal(50);
    sample.beforeAtMs = 1000;
    sample.observedKw = input.memberMeasRaw[i];
    sample.observedAtMs = 1100;
    sample.stationary = true;
    sample.writeGrid = AGC::PowerWriteGrid{Decimal("0.1"), Decimal(40), 65135, 400};
  }
  auto plan = [&](std::string_view total, size_t first = 0) {
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(total), 1200, AGVC::WeightedStrategy{}, first);
  };
  const auto add = plan("5985.5");
  ASSERT_TRUE(add);
  EXPECT_EQ(std::ranges::count(add->publish, true), 145);
  targets = add->targetsKw;
  round.adjustmentUsed = true;
  for (size_t i = 0; i < 145; ++i) {
    ASSERT_EQ(targets[i], Decimal("40.1"));
    round.members[i].firstAdjustedKw = targets[i];
    input.memberMeasRaw[i] = targets[i];
  }
  // 第一台恢复时 145 台都有余量，余数相同从游标起轮换。
  input.memberMeasRaw[145] = Decimal(40);
  const auto rotated = plan("6002.9", 29);
  ASSERT_TRUE(rotated);
  EXPECT_FALSE(rotated->publish[0]);
  EXPECT_TRUE(rotated->publish[29]);
  size_t cursor = 0;
  for (const auto total : {"6002.9", "6005.8", "6008.7", "6011.6", "6014.5"}) {
    const auto restore = plan(total, cursor);
    ASSERT_TRUE(restore) << total;
    EXPECT_EQ(std::ranges::count(restore->publish, true), 29);
    for (size_t i = 0; i < targets.size(); ++i) {
      if (!restore->publish[i]) continue;
      EXPECT_LT(i, 145u);
      EXPECT_EQ(targets[i], Decimal("40.1"));
      EXPECT_EQ(restore->targetsKw[i], Decimal(40));
    }
    targets = restore->targetsKw;
    cursor = restore->nextAllocationIndex.value_or(cursor);
    // 撤回设点已发，补偿成员尚未回读。重复同一个偏差不能再次发令。
    EXPECT_FALSE(plan(total, cursor));
    for (size_t i = 145; i < 150; ++i) {
      if (input.memberMeasRaw[i] == Decimal(40)) continue;
      input.memberMeasRaw[i] = Decimal(40);
      break;
    }
  }
  EXPECT_EQ(targets, std::vector<AGC::Decimal>(150, Decimal(40)));
}

// 验证：步长取实际写点，舍弃不足整步的偏差，兼顾偏移、单步限制和无有效参数的成员。
TEST(AgcControlTest, CompensationRespectsEncodedBaselineGridAndUnknownMembers) {
  auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(80, {40, 40});
  input.memberMeasurementGood = {true, true};
  AGC::PowerFeedbackRound round;
  round.members.resize(2);
  const std::vector<AGC::Decimal> targets{Decimal("40.03"), Decimal(40)};
  for (size_t i = 0; i < targets.size(); ++i) {
    auto &sample = round.members[i];
    sample.token = std::to_string(i);
    sample.originalKw = targets[i];
    sample.observedKw = i == 0 ? Decimal("40.05") : targets[i];
    sample.beforeKw = Decimal(50);
    sample.observedAtMs = 1100;
    sample.beforeAtMs = 1000;
    sample.stationary = true;
    input.memberMeasRaw[i] = sample.observedKw;
  }
  DataCenterProto::AgcPowerFeedback feedback;
  auto *grid = feedback.mutable_write_grid();
  grid->set_step_decimal("0.1");
  grid->set_setpoint_decimal("40.05");
  grid->set_increase_steps(2);
  grid->set_decrease_steps(65533);
  auto &sample = round.members[0];
  sample.RecordWriteGrid(feedback, targets[0]);
  ASSERT_TRUE(sample.writeGrid);
  auto plan = [&](std::string_view desired) {
    round.desiredTotalKw = Decimal(desired);
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal("80.05"), 1200, AGVC::WeightedStrategy{});
  };
  EXPECT_FALSE(plan("80.14"));
  const auto add = plan("80.45");
  ASSERT_TRUE(add);
  EXPECT_EQ(add->targetsKw[0], Decimal("40.25"));
  EXPECT_FALSE(add->publish[1]);
  // 初始目标 40.03 落在寄存器可表示的 40.05，撤回必须能恢复原目标及原始整数码。
  auto returning = round;
  returning.adjustmentUsed = true;
  returning.desiredTotalKw = Decimal("80.05");
  returning.members[0].firstAdjustedKw = add->targetsKw[0];
  input.memberMeasRaw[0] = Decimal("40.25");
  const auto restore = AGC::PlanPowerAdjustment(cfg, input, returning, add->targetsKw, Decimal("80.25"), 1200,
                                                AGVC::WeightedStrategy{});
  ASSERT_TRUE(restore);
  EXPECT_EQ(restore->targetsKw, targets);
  input.memberMeasRaw[0] = Decimal("40.05");
  auto *profile = input.controlProfile.add_members();
  profile->set_member_name("m1");
  profile->set_max_step_kw_decimal("0.09");
  EXPECT_FALSE(plan("80.45"));
  input.controlProfile.Clear();
  grid->set_step_decimal("0");
  sample.RecordWriteGrid(feedback, targets[0]);
  EXPECT_FALSE(plan("80.45"));
}

// 验证：粗步长不足一格时可将多步余量分给细步长成员，不能因进位多调，也不能越过方向闭锁。
TEST(AgcControlTest, MixedStepsRedistributeRemainderWithoutCrossingTheGap) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_weight(9);
  cfg.mutable_members(1)->set_weight(1);
  auto input = MakeBaseInput(81, {40, 40});
  input.memberMeasurementGood = {true, true};
  AGC::PowerFeedbackRound round;
  round.members.resize(2);
  round.desiredTotalKw = Decimal("80.69");
  for (size_t i = 0; i < 2; ++i) {
    auto &sample = round.members[i];
    sample.token = std::to_string(i);
    sample.originalKw = sample.observedKw = Decimal(40);
    sample.beforeKw = Decimal(50);
    sample.beforeAtMs = 1000;
    sample.observedAtMs = 1100;
    sample.stationary = true;
    sample.writeGrid = AGC::PowerWriteGrid{Decimal(i == 0 ? "1" : "0.1"), Decimal(40), 65135, 400};
  }
  auto plan = [&] {
    return AGC::PlanPowerAdjustment(cfg, input, round, input.memberMeasRaw, Decimal(80), 1200, AGVC::WeightedStrategy{});
  };
  const auto add = plan();
  ASSERT_TRUE(add);
  EXPECT_FALSE(add->publish[0]);
  EXPECT_EQ(add->targetsKw[1], Decimal("40.6"));
  input.memberDirectionConstraints.resize(2);
  input.memberDirectionConstraints[1].increaseBlocked = true;
  EXPECT_FALSE(plan());
}

// 验证：下调补偿部分撤回后，相同偏差不能反复上调。后续新增恢复量仍能继续撤回。
TEST(AgcControlTest, PartialWithdrawalDoesNotReuseUnchangedMeasurement) {
  auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(100, {40, 58});
  input.memberMeasurementGood = {true, true};
  AGC::PowerFeedbackRound round;
  round.members.resize(2);
  round.desiredTotalKw = Decimal(100);
  round.adjustmentUsed = true;
  auto &sample = round.members[0];
  sample.token = "decreased";
  sample.originalKw = Decimal(50);
  sample.firstAdjustedKw = Decimal(40);
  round.members[1].originalKw = Decimal(50);
  std::vector<AGC::Decimal> targets{Decimal(40), Decimal(50)};
  auto plan = [&](int total) {
    return AGC::PlanPowerAdjustment(cfg, input, round, targets, Decimal(total), 1200, AGVC::WeightedStrategy{});
  };
  const auto first = plan(98);
  ASSERT_TRUE(first);
  targets = first->targetsKw;
  EXPECT_EQ(targets[0], Decimal(42));
  EXPECT_FALSE(plan(98));
  // 过了观察期也不能忽略已经下发、仍未体现在实测里的回撤。
  round.closed = true;
  sample.adjustmentConfirmed = true;
  EXPECT_FALSE(plan(98));
  input.memberMeasRaw[1] = Decimal(55);
  const auto second = plan(95);
  ASSERT_TRUE(second);
  EXPECT_EQ(second->targetsKw[0], Decimal(45));
}

// 验证：已到位的 PI 设定和超过主站目标时可按组回调，同时尊重方向闭锁、步长、斜率和成员下限。
TEST(AgcControlTest, SettledOvershootRespectsLimitsAndNeverReplaysDelta) {
  auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(60, {26, 40});
  input.controlPeriodSeconds = 1;
  input.memberMeasurementGood = {true, true};
  input.memberDirectionConstraints.resize(2);
  input.memberDirectionConstraints[1].decreaseBlocked = true;
  auto *profile = input.controlProfile.add_members();
  profile->set_member_name("m1");
  profile->set_max_step_kw(3);
  profile->set_max_ramp_kw_per_s(2);
  AGC::PowerFeedbackRound round;
  round.desiredTotalKw = Decimal(60);
  round.members.resize(2);
  for (size_t i = 0; i < 2; ++i) {
    auto &member = round.members[i];
    member.token = "member-" + std::to_string(i);
    member.originalKw = input.memberMeasRaw[i];
    member.beforeKw = Decimal(i == 0 ? 10 : 20);
    member.beforeAtMs = 100;
    member.observedAtMs = 1100;
    member.observedKw = member.originalKw;
    member.stationary = true;
  }
  auto plan = [&] {
    return AGC::PlanPowerAdjustment(cfg, input, round, input.memberMeasRaw, Decimal(66), 1200, AGVC::WeightedStrategy{});
  };
  round.members.front().stationary = false;
  EXPECT_FALSE(plan());
  round.members.front().stationary = true;
  const auto first = plan();
  ASSERT_TRUE(first);
  EXPECT_EQ(first->targetsKw, (std::vector<AGC::Decimal>{Decimal(24), Decimal(40)}));
  profile->set_max_ramp_kw_per_s(0);
  const auto step = plan();
  ASSERT_TRUE(step);
  EXPECT_EQ(step->targetsKw.front(), Decimal(23));
  cfg.mutable_members(0)->set_min_kw(25);
  const auto lower = plan();
  ASSERT_TRUE(lower);
  EXPECT_EQ(lower->targetsKw.front(), Decimal(25));
  cfg.mutable_members(0)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_DELTA);
  EXPECT_FALSE(plan());
  cfg.mutable_members(0)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  input.memberMaintenanceBlocked = {true, false};
  EXPECT_FALSE(plan());
}

// 验证：周期分配模式强制校验计算周期和命令周期范围。
TEST(AgcControlTest, PeriodicAllocationModeValidatesPeriods) {
  auto cfg = MakeBaseConfig();
  cfg.set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  cfg.set_calculation_execution_period_seconds(0.5);
  cfg.set_command_control_period_seconds(4.0);
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
  cfg.set_calculation_execution_period_seconds(1.0);
  cfg.set_command_control_period_seconds(31.0);
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
  cfg.set_command_control_period_seconds(4.0);
  EXPECT_TRUE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：量测有效期缺省兼容，非零配置仅适用于可控成员且须在有效范围内。
TEST(AgcControlTest, MeasurementValidityRequiresControllableMemberAndValidDuration) {
  auto cfg = MakeBaseConfig();
  auto *member = cfg.mutable_members(0);
  for (const auto validityMs : {0u, 1000u, 3600000u}) {
    member->set_measurement_validity_ms(validityMs);
    EXPECT_TRUE(AGC::ValidateGroupConfig(cfg).ok()) << validityMs;
  }
  for (const auto validityMs : {999u, 3600001u}) {
    member->set_measurement_validity_ms(validityMs);
    EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok()) << validityMs;
  }
  member->set_controllable(false);
  member->clear_p_set();
  member->set_measurement_validity_ms(10000);
  EXPECT_FALSE(AGC::ValidateGroupConfig(cfg).ok());
  member->set_measurement_validity_ms(0);
  EXPECT_TRUE(AGC::ValidateGroupConfig(cfg).ok());
}

// 验证：调试目标覆盖临时总目标，但不改变原有成员分配策略。
TEST(AgcControlTest, DesiredTotalOverrideUsesTemporaryTuningTarget) {
  auto cfg = MakeBaseConfig();
  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(10.0, {0.0, 0.0});
  input.hasDesiredTotalOverride = true;
  input.desiredTotalOverrideKw = Decimal("80");

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->desiredTotalKw), 80.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[0]), 80.0 / 3.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 160.0 / 3.0, 1e-6);
}

// 验证：DELTA_BASE_LAST_TARGET 使用上一轮期望总目标值作为基准。
TEST(AgcControlTest, DeltaBaseLastTargetUsesDesiredTotal) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(5.0, {10.0, 10.0});
  input.hasLastDesiredTotalKw = true;
  input.lastDesiredTotalKw = Decimal("50");

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->desiredTotalKw), 55.0, 1e-6);
  EXPECT_NEAR(Legacy(out->actualTargetKw), 55.0, 1e-6);
}

// 验证：成员设定为 DELTA/LAST_TARGET 时发布工程量增量值。
TEST(AgcControlTest, MemberDeltaBaseLastTargetPublishesDelta) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->set_weight(1);
  cfg.mutable_members(1)->set_weight(1);
  cfg.mutable_members(0)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(0)->mutable_p_set()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
  cfg.mutable_members(1)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(1)->mutable_p_set()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(40.0, {10.0, 10.0});
  input.hasLastMemberTargetKw = {true, true};
  input.lastMemberTargetKw = {Decimal("15"), Decimal("15")};

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberPublishKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberPublishKw[0]), 5.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberPublishKw[1]), 5.0, 1e-6);
}

// 验证：成员上限受限时返回 unallocated。
TEST(AgcControlTest, AllocationUnallocatedWhenMembersSaturated) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->set_max_kw(10.0);
  cfg.mutable_members(1)->set_max_kw(10.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(50.0, {0.0, 0.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_GT(out->unallocatedKw, Decimal("0"));
  EXPECT_NEAR(Legacy(out->actualTargetKw), 20.0, 1e-6);
}

// 验证：成员下限受限时仍会抬高目标到最小出力约束。
TEST(AgcControlTest, AllocationHonorsMemberMinLimits) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_min_kw(10.0);
  cfg.mutable_members(1)->set_min_kw(20.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(0.0, {0.0, 0.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberTargetKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberTargetKw[0]), 10.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 20.0, 1e-6);
  EXPECT_LT(out->unallocatedKw, Decimal("0"));
  EXPECT_NEAR(Legacy(out->actualTargetKw), 30.0, 1e-6);
}

// 验证：缺少命令输入时不输出控制结果。
TEST(AgcControlTest, MissingCommandReturnsNullopt) {
  auto cfg = MakeBaseConfig();
  AGVC::WeightedStrategy strategy;
  AGC::ControlInput input;
  input.hasCmdRaw = false;
  input.hasMemberMeasRaw = {true, true};
  input.memberMeasRaw = {Decimal("10"), Decimal("10")};

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  EXPECT_FALSE(out.has_value());
}

// 验证：DELTA_BASE_BASE_TAG 使用 base_tag 的缩放/偏移换算作为基准。
TEST(AgcControlTest, DeltaBaseBaseTagUsesScaledBase) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_BASE_TAG);
  cfg.mutable_p_cmd()->set_base_tag("P_BASE");
  cfg.mutable_p_cmd()->mutable_signal()->set_scale(2.0);
  cfg.mutable_p_cmd()->mutable_signal()->set_offset(5.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(3.0, {0.0, 0.0});
  input.baseRawByTag["P_BASE"] = Decimal("10");  // 基准值 = 10 * 2 + 5 = 25

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->desiredTotalKw), 31.0, 1e-6);
  EXPECT_NEAR(Legacy(out->actualTargetKw), 31.0, 1e-6);
}

// 验证：绝对目标输入不会做逐步逼近，本轮直接按 desiredTotalKw 分配。
TEST(AgcControlTest, DirectTargetUsesDesiredTotalWithoutProgressiveStep) {
  auto cfg = MakeBaseConfig();

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(105.0, {50.0, 50.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->desiredTotalKw), 105.0, 1e-6);
  EXPECT_NEAR(Legacy(out->actualTargetKw), 105.0, 1e-6);
  EXPECT_TRUE(out->hasLastDesiredTotalKw);
  EXPECT_NEAR(Legacy(out->nextLastDesiredTotalKw), 105.0, 1e-6);
}

// 验证：成员 DELTA/LAST_TARGET 输出后仍会维护上一轮成员目标值缓存。
TEST(AgcControlTest, MemberDeltaBaseLastTargetKeepsMemberTargetCache) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_weight(1);
  cfg.mutable_members(1)->set_weight(1);
  cfg.mutable_members(0)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(0)->mutable_p_set()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
  cfg.mutable_members(1)->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(1)->mutable_p_set()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(40.0, {10.0, 10.0});
  input.hasLastMemberTargetKw = {true, true};
  input.lastMemberTargetKw = {Decimal("15"), Decimal("15")};

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->hasLastMemberTargetKw.size(), 2u);
  ASSERT_EQ(out->nextLastMemberTargetKw.size(), 2u);
  EXPECT_TRUE(out->hasLastMemberTargetKw[0]);
  EXPECT_TRUE(out->hasLastMemberTargetKw[1]);
  EXPECT_NEAR(Legacy(out->nextLastMemberTargetKw[0]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->nextLastMemberTargetKw[1]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberPublishKw[0]), 5.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberPublishKw[1]), 5.0, 1e-6);
}

// 验证：成员设定发布值使用工程量口径，不因输出 SignalSpec 的 scale/offset 被反向换算。
TEST(AgcControlTest, MemberSetpointPublishesEngineeringValueWithoutReverseScale) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_weight(1);
  cfg.mutable_members(1)->set_weight(1);
  cfg.mutable_members(0)->mutable_p_set()->mutable_signal()->set_scale(2.0);
  cfg.mutable_members(0)->mutable_p_set()->mutable_signal()->set_offset(5.0);
  cfg.mutable_members(1)->mutable_p_set()->mutable_signal()->set_scale(2.0);
  cfg.mutable_members(1)->mutable_p_set()->mutable_signal()->set_offset(5.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(40.0, {0.0, 0.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberPublishKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberPublishKw[0]), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->memberPublishKw[1]), 20.0, 1e-6);
}

// 验证：四路量测第一组求和时，总实时测量发布工程量且不受输出 scale/offset 反向影响。
TEST(AgcControlTest, 四路量测第一组求和保持工程量) {
  auto cfg = MakeFourMemberConfig();
  cfg.mutable_outputs()->mutable_p_total_meas()->set_scale(2.0);
  cfg.mutable_outputs()->mutable_p_total_meas()->set_offset(5.0);

  auto input = MakeBaseInput(0.0, {35.895, 35.920, 35.901, 35.898});
  auto totalMeasKw = Decimal("0");
  const auto publishValue = AGC::ComputeTotalMeasKw(cfg, input, &totalMeasKw);
  ASSERT_TRUE(publishValue.has_value());
  EXPECT_EQ(totalMeasKw.ToFixedString(), "143.61400000000000000000");
  EXPECT_EQ(publishValue->ToFixedString(), "143.61400000000000000000");
}

// 验证：四路量测第二组求和结果精确为 Modbus 工程量之和。
TEST(AgcControlTest, 四路量测第二组求和保持工程量) {
  auto cfg = MakeFourMemberConfig();
  cfg.mutable_outputs()->mutable_p_total_meas()->set_scale(2.0);
  cfg.mutable_outputs()->mutable_p_total_meas()->set_offset(5.0);

  auto input = MakeBaseInput(0.0, {36.492, 36.485, 36.491, 36.506});
  auto totalMeasKw = Decimal("0");
  const auto publishValue = AGC::ComputeTotalMeasKw(cfg, input, &totalMeasKw);
  ASSERT_TRUE(publishValue.has_value());
  EXPECT_EQ(totalMeasKw.ToFixedString(), "145.97400000000000000000");
  EXPECT_EQ(publishValue->ToFixedString(), "145.97400000000000000000");
}

// 验证：成员量测缺失时沿用现有接口的“仅汇总已到达成员”语义，不读取缺失槽位中的陈旧值。
TEST(AgcControlTest, 缺失成员量测遵循现有汇总语义) {
  auto cfg = MakeFourMemberConfig();
  auto input = MakeBaseInput(0.0, {35.895, 999.0, 35.901, 35.898});
  input.hasMemberMeasRaw[1] = false;

  auto totalMeasKw = Decimal("0");
  const auto publishValue = AGC::ComputeTotalMeasKw(cfg, input, &totalMeasKw);
  ASSERT_TRUE(publishValue.has_value());
  EXPECT_EQ(totalMeasKw.ToFixedString(), "107.69400000000000000000");
  EXPECT_EQ(publishValue->ToFixedString(), "107.69400000000000000000");
}

// 验证：两路兼容场景下，总实时输出发布工程量，不因 outputs.p_total_meas 的 scale/offset 被反向换算。
TEST(AgcControlTest, TotalMeasurementPublishesEngineeringValueWithoutReverseScale) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_outputs()->mutable_p_total_meas()->set_scale(2.0);
  cfg.mutable_outputs()->mutable_p_total_meas()->set_offset(5.0);

  auto input = MakeBaseInput(0.0, {10.0, 20.0});

  auto totalMeasKw = Decimal("0");
  const auto publishValue = AGC::ComputeTotalMeasKw(cfg, input, &totalMeasKw);
  ASSERT_TRUE(publishValue.has_value());
  EXPECT_NEAR(Legacy(totalMeasKw), 30.0, 1e-6);
  EXPECT_NEAR(Legacy(*publishValue), 30.0, 1e-6);
}

// 验证：启用通信参与规则后，掉线成员退出，剩余成员按原目标重分配，恢复后重新加入。
TEST(AgcControlTest, CommunicationMaskReallocatesOriginalTargetAndRecovers) {
  auto cfg = MakeBaseConfig();
  *cfg.add_members() = cfg.members(0);
  cfg.mutable_members(2)->set_member_name("m3");
  cfg.mutable_members(2)->mutable_p_set()->mutable_signal()->set_tag("M3_SET");
  for (auto &member : *cfg.mutable_members()) {
    member.set_capacity_kw(200);
    member.set_weight(1);
  }
  auto input = MakeBaseInput(300, {80, 90, 100});
  input.enableFeedbackCorrection = false;
  input.memberAvailable = {true, true, true};
  AGVC::WeightedStrategy strategy;
  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  for (const auto &target : out->memberTargetKw) EXPECT_EQ(target, Decimal(100));
  input.memberAvailable[0] = false;
  out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_FALSE(out->memberPublish[0]);
  EXPECT_FALSE(out->hasLastMemberTargetKw[0]);
  EXPECT_EQ(out->memberTargetKw[1], Decimal(150));
  EXPECT_EQ(out->memberTargetKw[2], Decimal(150));
  EXPECT_EQ(out->passiveKw, Decimal(0));
  EXPECT_EQ(out->totalMeasKw, Decimal(190));
  input.memberAvailable[0] = true;
  out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  for (const auto &target : out->memberTargetKw) EXPECT_EQ(target, Decimal(100));
}

// 验证：通信规则启用时，不可控成员即使在线也不参与计算或扣减总目标。
TEST(AgcControlTest, CommunicationModeExcludesUncontrollableMemberPower) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);
  auto input = MakeBaseInput(60, {20, 10});
  input.memberAvailable = {true, true};
  AGVC::WeightedStrategy strategy;
  const auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_FALSE(out->memberPublish[0]);
  EXPECT_EQ(out->passiveKw, Decimal(0));
  EXPECT_EQ(out->totalMeasKw, Decimal(10));
  EXPECT_EQ(out->targetControllableKw, Decimal(60));
  EXPECT_EQ(out->memberTargetKw[1], Decimal(60));
}

// 验证：全部掉线不产生任何成员设点，目标作为未分配量报告。
TEST(AgcControlTest, AllMembersOfflinePublishNoSetpoints) {
  const auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(150, {50, 50});
  input.memberAvailable = {false, false};
  AGVC::WeightedStrategy strategy;
  const auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->memberPublish, (std::vector<bool>{false, false}));
  EXPECT_EQ(out->actualTargetKw, Decimal(0));
  EXPECT_EQ(out->unallocatedKw, Decimal(150));
}

// 验证：剩余容量不足时保留约束并报告差额，不给掉线成员分配。
TEST(AgcControlTest, OfflineCapacityCannotAbsorbUnallocatedTarget) {
  const auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(150, {50, 50});
  input.memberAvailable = {false, true};
  AGVC::WeightedStrategy strategy;
  const auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_FALSE(out->memberPublish[0]);
  EXPECT_EQ(out->memberTargetKw[1], Decimal(100));
  EXPECT_EQ(out->unallocatedKw, Decimal(50));
}

// 验证：失联成员不继续积累积分，恢复前不保留可发布目标。
TEST(AgcControlTest, OfflineMemberClearsIntegralMemoryAndTarget) {
  const auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(100, {0, 0});
  input.memberAvailable = {false, true};
  input.integralMemoryKw = {Decimal(80), Decimal(0)};
  input.hasLastMemberTargetKw = {true, true};
  input.lastMemberTargetKw = {Decimal(80), Decimal(20)};
  AGVC::WeightedStrategy strategy;
  const auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->nextIntegralMemoryKw[0], Decimal(0));
  EXPECT_FALSE(out->hasLastMemberTargetKw[0]);
  EXPECT_FALSE(out->memberPublish[0]);
}

// 验证：参与掩码缺少成员时按不可用处理，不能默认加入分配。
TEST(AgcControlTest, TruncatedCommunicationMaskFailsClosed) {
  const auto cfg = MakeBaseConfig();
  auto input = MakeBaseInput(80, {0, 0});
  input.memberAvailable = {true};
  AGVC::WeightedStrategy strategy;
  const auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_TRUE(out->memberPublish[0]);
  EXPECT_FALSE(out->memberPublish[1]);
  EXPECT_EQ(out->memberTargetKw[0], Decimal(80));
}

// 验证：理论容量保留配置总量，动态上下限仅统计在线可控成员。
TEST(AgcControlTest, DynamicLimitsUseOnlyAvailableControllableCapacity) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_min_kw(10);
  cfg.mutable_members(1)->set_min_kw(20);
  AGC::ControlInput input;
  input.memberAvailable = {false, true};
  const auto out = AGC::ComputeDefaultPointOutput(cfg, input);
  EXPECT_EQ(out.theoreticalLowerKw, Decimal(30));
  EXPECT_EQ(out.theoreticalUpperKw, Decimal(200));
  EXPECT_EQ(out.dynamicLowerKw, Decimal(20));
  EXPECT_EQ(out.dynamicUpperKw, Decimal(100));
  EXPECT_EQ(out.dynamicQuality, DataCenterProto::QUALITY_GOOD);
}

// 验证：未关联通信输入的旧配置继续沿用原被动出力口径。
TEST(AgcControlTest, UncontrollableMemberIsPassiveOutput) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);

  AGVC::WeightedStrategy strategy;
  auto input = MakeBaseInput(60.0, {20.0, 0.0});

  auto out = AGC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(Legacy(out->passiveKw), 20.0, 1e-6);
  EXPECT_NEAR(Legacy(out->targetControllableKw), 40.0, 1e-6);
  ASSERT_EQ(out->memberTargetKw.size(), 2u);
  EXPECT_NEAR(Legacy(out->memberTargetKw[1]), 40.0, 1e-6);
}

// 验证：默认上下限点按当前控制口径计算，缺测的不可控成员按 0 参与动态上下限并置 BAD 质量。
TEST(AgcControlTest, DefaultPointOutputUsesZeroFallbackForMissingUncontrollableMember) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);
  cfg.mutable_members(1)->set_min_kw(10.0);
  cfg.mutable_members(1)->set_max_kw(80.0);

  AGC::ControlInput input;
  input.hasMemberMeasRaw = {false, false};
  input.memberMeasRaw = {Decimal("0"), Decimal("0")};

  const auto out = AGC::ComputeDefaultPointOutput(cfg, input);
  EXPECT_NEAR(Legacy(out.theoreticalLowerKw), 10.0, 1e-6);
  EXPECT_NEAR(Legacy(out.theoreticalUpperKw), 80.0, 1e-6);
  EXPECT_NEAR(Legacy(out.dynamicLowerKw), 10.0, 1e-6);
  EXPECT_NEAR(Legacy(out.dynamicUpperKw), 80.0, 1e-6);
  EXPECT_EQ(out.dynamicQuality, DataCenterProto::QUALITY_BAD);
  EXPECT_EQ(out.uncontrollableMemberCount, 1u);
  EXPECT_EQ(out.missingUncontrollableMemberCount, 1u);
}

// 验证：不可控成员实际值就绪后，会抬高动态上下限并恢复 GOOD 质量。
TEST(AgcControlTest, DefaultPointOutputAddsMeasuredUncontrollablePowerToDynamicLimits) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);
  cfg.mutable_members(1)->set_min_kw(10.0);
  cfg.mutable_members(1)->set_max_kw(80.0);

  AGC::ControlInput input;
  input.hasMemberMeasRaw = {true, false};
  input.memberMeasRaw = {Decimal("20"), Decimal("0")};

  const auto out = AGC::ComputeDefaultPointOutput(cfg, input);
  EXPECT_NEAR(Legacy(out.theoreticalLowerKw), 10.0, 1e-6);
  EXPECT_NEAR(Legacy(out.theoreticalUpperKw), 80.0, 1e-6);
  EXPECT_NEAR(Legacy(out.dynamicLowerKw), 30.0, 1e-6);
  EXPECT_NEAR(Legacy(out.dynamicUpperKw), 100.0, 1e-6);
  EXPECT_EQ(out.dynamicQuality, DataCenterProto::QUALITY_GOOD);
  EXPECT_EQ(out.uncontrollableMemberCount, 1u);
  EXPECT_EQ(out.missingUncontrollableMemberCount, 0u);
}
