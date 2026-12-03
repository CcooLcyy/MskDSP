#include <gtest/gtest.h>

#include <string_view>
#include <vector>

#include "AVCControl.h"
#include "mskdsp/AgvcControlMode.hpp"
#include "AVCGroupValidation.h"
#include "AVCLocalVoltagePolicy.h"

namespace {

using Decimal = mskdsp::numeric::Decimal20;

Decimal DecimalValue(std::string_view text) {
  auto value = Decimal::Parse(text);
  EXPECT_TRUE(value.has_value());
  return value.value_or(Decimal{});
}

Decimal DecimalValue(double value) {
  auto decimal = Decimal::FromDouble(value);
  EXPECT_TRUE(decimal.has_value());
  return decimal.value_or(Decimal{});
}

double LegacyValue(const Decimal& value) {
  return value.ToDouble().value_or(0.0);
}

AVCProto::LocalVoltagePolicy MakeLocalPolicy() {
  AVCProto::LocalVoltagePolicy policy;
  policy.set_kp("2");
  policy.set_measurement_resolution("0.1");
  auto* first = policy.add_bands();
  first->set_start_minute(0);
  first->set_end_minute(480);
  first->set_lower_voltage("228");
  first->set_upper_voltage("233.3");
  auto* second = policy.add_bands();
  second->set_start_minute(480);
  second->set_end_minute(1440);
  second->set_lower_voltage("230");
  second->set_upper_voltage("237");
  return policy;
}

// 验证：自动裕量精确向上取整，手动裕量必须适用于全日各时段。
TEST(AvcLocalVoltagePolicyTest, ValidatesCoverageAndRoundsMarginUp) {
  auto policy = MakeLocalPolicy();
  auto parsed = AVC::ParseLocalVoltagePolicy(policy);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->bands[0].margin, DecimalValue("1.1"));
  EXPECT_EQ(parsed->bands[1].margin, DecimalValue("1.4"));
  policy.mutable_bands(1)->set_start_minute(481);
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.mutable_bands(1)->set_start_minute(479);
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.mutable_bands(1)->set_start_minute(480);
  policy.mutable_bands(1)->set_end_minute(1439);
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.mutable_bands(1)->set_end_minute(1440);
  policy.set_kp("0");
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.set_kp("2");
  policy.mutable_bands(0)->set_lower_voltage("-1");
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.mutable_bands(0)->set_lower_voltage("228");
  policy.mutable_bands(0)->set_upper_voltage("228.2");
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
  policy.set_manual_margin("0.05");
  policy.clear_measurement_resolution();
  parsed = AVC::ParseLocalVoltagePolicy(policy);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->bands[1].margin, DecimalValue("0.05"));
  policy.set_manual_margin("0.1");
  EXPECT_FALSE(AVC::ParseLocalVoltagePolicy(policy));
}

// 验证：严格越界才开始纠偏，达到内侧阈值即停止，跨过另一侧外边界立即反向。
TEST(AvcLocalVoltagePolicyTest, UsesDirectionalHysteresis) {
  auto parsed = AVC::ParseLocalVoltagePolicy(MakeLocalPolicy());
  ASSERT_TRUE(parsed);
  AVC::LocalVoltageEvaluator evaluator;
  const auto evaluate = [&](std::string_view voltage) {
    return evaluator.TargetVoltage(*parsed, 0, DecimalValue(voltage));
  };
  EXPECT_FALSE(evaluate("228"));
  EXPECT_FALSE(evaluate("233.3"));
  EXPECT_EQ(evaluate("227"), DecimalValue("229.1"));
  EXPECT_EQ(evaluate("229"), DecimalValue("229.1"));
  EXPECT_FALSE(evaluate("229.1"));
  EXPECT_FALSE(evaluate("228.9"));
  EXPECT_EQ(evaluate("234"), DecimalValue("232.2"));
  EXPECT_EQ(evaluate("233"), DecimalValue("232.2"));
  EXPECT_FALSE(evaluate("232.2"));
  EXPECT_EQ(evaluate("234"), DecimalValue("232.2"));
  EXPECT_EQ(evaluate("227"), DecimalValue("229.1"));
}

// 验证：换段和午夜即使保持相同量测也重新判断，而不是沿用上一段纠偏方向。
TEST(AvcLocalVoltagePolicyTest, ResetsAtBandBoundaryAndMidnight) {
  auto parsed = AVC::ParseLocalVoltagePolicy(MakeLocalPolicy());
  ASSERT_TRUE(parsed);
  AVC::LocalVoltageEvaluator evaluator;
  EXPECT_EQ(parsed->BandIndex(479), 0u);
  EXPECT_EQ(parsed->BandIndex(480), 1u);
  EXPECT_EQ(parsed->BandIndex(1439), 1u);
  const auto voltage = DecimalValue("234");
  EXPECT_EQ(evaluator.TargetVoltage(*parsed, 479, voltage), DecimalValue("232.2"));
  EXPECT_FALSE(evaluator.TargetVoltage(*parsed, 480, voltage));
  EXPECT_FALSE(evaluator.TargetVoltage(*parsed, 1439, voltage));
  EXPECT_EQ(evaluator.TargetVoltage(*parsed, 0, voltage), DecimalValue("232.2"));
  EXPECT_FALSE(evaluator.TargetVoltage(*parsed, 1440, voltage));
}

AVCProto::GroupConfig MakeBaseConfig() {
  AVCProto::GroupConfig cfg;
  cfg.set_group_name("g-1");
  cfg.mutable_voltage_meas()->set_tag("V_MEAS");
  cfg.mutable_voltage_meas()->set_unit("pu");
  cfg.mutable_voltage_cmd()->set_tag("V_CMD");
  cfg.mutable_voltage_cmd()->set_unit("pu");
  cfg.mutable_voltage_control()->set_kp(100.0);
  cfg.mutable_voltage_control()->set_deadband(0.0);

  auto* m1 = cfg.add_members();
  m1->set_member_name("m1");
  m1->set_controllable(true);
  m1->set_weight(1.0);
  m1->set_q_min_kvar(0.0);
  m1->set_q_max_kvar(100.0);
  m1->mutable_q_meas()->set_tag("M1_Q_MEAS");
  m1->mutable_q_meas()->set_unit("kVar");
  m1->mutable_q_set()->mutable_signal()->set_tag("M1_Q_SET");
  m1->mutable_q_set()->mutable_signal()->set_unit("kVar");
  m1->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  auto* m2 = cfg.add_members();
  m2->set_member_name("m2");
  m2->set_controllable(true);
  m2->set_weight(1.0);
  m2->set_q_min_kvar(0.0);
  m2->set_q_max_kvar(100.0);
  m2->mutable_q_meas()->set_tag("M2_Q_MEAS");
  m2->mutable_q_meas()->set_unit("kVar");
  m2->mutable_q_set()->mutable_signal()->set_tag("M2_Q_SET");
  m2->mutable_q_set()->mutable_signal()->set_unit("kVar");
  m2->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  return cfg;
}

AVC::ControlInput MakeVoltageInput(double voltageCmdRaw, double voltageMeasRaw, const std::vector<double>& qMeasRaw) {
  AVC::ControlInput input;
  input.hasVoltageCmdRaw = true;
  input.voltageCmdRaw = DecimalValue(voltageCmdRaw);
  input.hasVoltageMeasRaw = true;
  input.voltageMeasRaw = DecimalValue(voltageMeasRaw);
  input.hasMemberQMeasRaw.assign(qMeasRaw.size(), true);
  for (const auto value : qMeasRaw) {
    input.memberQMeasRaw.emplace_back(DecimalValue(value));
  }
  return input;
}

AVC::ControlInput MakeQTotalInput(double qCmdRaw, const std::vector<double>& qMeasRaw) {
  AVC::ControlInput input;
  input.hasQTotalCmdRaw = true;
  input.qTotalCmdRaw = DecimalValue(qCmdRaw);
  input.hasMemberQMeasRaw.assign(qMeasRaw.size(), true);
  for (const auto value : qMeasRaw) {
    input.memberQMeasRaw.emplace_back(DecimalValue(value));
  }
  return input;
}

}  // namespace

// 验证：全部可控成员的已发布绝对设定值到同一方向边界才置位，离开边界随即解除。
TEST(AvcControlTest, DirectionBlocksRequireAllControllableTargetsAtTheSameLimit) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_q_min_kvar_decimal("-20");
  cfg.mutable_members(0)->set_q_max_kvar_decimal("30");
  cfg.mutable_members(1)->set_q_min_kvar_decimal("-40");
  cfg.mutable_members(1)->set_q_max_kvar_decimal("80");
  cfg.add_members()->set_controllable(false);

  auto check = [&](std::string_view first, std::string_view second,
                   bool increaseBlocked, bool decreaseBlocked) {
    const auto output = AVC::ComputeDirectionBlockOutput(
        cfg, {true, true}, {DecimalValue(first), DecimalValue(second)});
    EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
    EXPECT_EQ(output.increaseBlocked, increaseBlocked);
    EXPECT_EQ(output.decreaseBlocked, decreaseBlocked);
  };
  check("30", "79.99999999999999999999", false, false);
  check("30", "80", true, false);
  check("30", "70", false, false);
  check("-19.99999999999999999999", "-40", false, false);
  check("-20", "-40", false, true);
  check("-19", "-40", false, false);
}

// 验证：缺少任一可控成员的已发布设定值时，两方向均为未知品质。
TEST(AvcControlTest, DirectionBlocksAreUnknownUntilEveryControllableTargetIsKnown) {
  const auto cfg = MakeBaseConfig();
  const auto output = AVC::ComputeDirectionBlockOutput(
      cfg, {true, false}, {DecimalValue("100"), DecimalValue("100")});
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_BAD);
  EXPECT_FALSE(output.increaseBlocked);
  EXPECT_FALSE(output.decreaseBlocked);
}

// 验证：无可控成员或全部可控成员的上下限相等时，两方向均闭锁。
TEST(AvcControlTest, DirectionBlocksBothDirectionsWhenNoAdjustmentIsPossible) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);
  cfg.mutable_members(1)->set_controllable(false);
  auto output = AVC::ComputeDirectionBlockOutput(cfg, {}, {});
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
  EXPECT_TRUE(output.increaseBlocked);
  EXPECT_TRUE(output.decreaseBlocked);

  cfg.mutable_members(1)->set_controllable(true);
  cfg.mutable_members(1)->set_q_min_kvar_decimal("-9.25");
  cfg.mutable_members(1)->set_q_max_kvar_decimal("-9.25");
  output = AVC::ComputeDirectionBlockOutput(
      cfg, {false, true}, {Decimal{}, DecimalValue("-9.25")});
  EXPECT_EQ(output.quality, DataCenterProto::QUALITY_GOOD);
  EXPECT_TRUE(output.increaseBlocked);
  EXPECT_TRUE(output.decreaseBlocked);
}

// 验证：AVC 目标电压和总无功命令均可配置合法的计算周期与命令最小间隔。
TEST(AvcControlTest, CyclicModeAcceptsVoltageAndQTotalCommands) {
  auto cfg = MakeBaseConfig();
  cfg.set_control_mode(AGVC::kPeriodicAllocation<AVCProto::ControlMode>);
  cfg.set_calculation_execution_period_seconds(1.0);
  cfg.set_command_control_period_seconds(4.0);
  const auto voltageStatus = AVC::ValidateGroupConfig(cfg);
  EXPECT_TRUE(voltageStatus.ok()) << voltageStatus.error_message();

  cfg.clear_voltage_cmd();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  EXPECT_TRUE(AVC::ValidateGroupConfig(cfg).ok());
}

// 验证：AVC 优先使用十进制文本配置，并在总无功换算与加权分配中保持 20 位小数语义。
TEST(AvcControlTest, DecimalConfigurationAndInputsRemainExactThroughAllocation) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_scale(9.0);
  cfg.mutable_q_total_cmd()->mutable_signal()->set_scale_decimal("0.1");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_offset(9.0);
  cfg.mutable_q_total_cmd()->mutable_signal()->set_offset_decimal("0.2");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->set_weight(9.0);
  cfg.mutable_members(0)->set_weight_decimal("1");
  cfg.mutable_members(1)->set_weight(9.0);
  cfg.mutable_members(1)->set_weight_decimal("2");
  cfg.mutable_members(0)->set_q_max_kvar_decimal("1");
  cfg.mutable_members(1)->set_q_max_kvar_decimal("1");

  AVC::ControlInput input;
  input.hasQTotalCmdRaw = true;
  input.qTotalCmdRaw = DecimalValue("1");
  input.hasMemberQMeasRaw = {true, true};
  input.memberQMeasRaw = {DecimalValue("0.1"), DecimalValue("0.2")};

  AGVC::WeightedStrategy strategy;
  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_EQ(out->totalQMeasKvar.ToFixedString(), "0.30000000000000000000");
  EXPECT_EQ(out->rawDesiredTotalQKvar.ToFixedString(), "0.30000000000000000000");
  EXPECT_EQ(out->memberTargetQKvar[0].ToFixedString(), "0.10000000000000000000");
  EXPECT_EQ(out->memberTargetQKvar[1].ToFixedString(), "0.20000000000000000000");
}

// 验证：非法 Decimal20 配置不会回退旧 double，负 deadband 按不过滤语义允许配置。
TEST(AvcControlTest, DecimalValidationRejectsInvalidTextAndAllowsNegativeDeadband) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_voltage_control()->set_kp(100.0);
  cfg.mutable_voltage_control()->set_kp_decimal("非法");
  EXPECT_FALSE(AVC::ValidateGroupConfig(cfg).ok());

  cfg.mutable_voltage_control()->clear_kp_decimal();
  cfg.mutable_voltage_control()->set_deadband_decimal("-0.01");
  EXPECT_TRUE(AVC::ValidateGroupConfig(cfg).ok());

  cfg.mutable_voltage_meas()->set_scale(1.0);
  cfg.mutable_voltage_meas()->set_scale_decimal("1.2.3");
  EXPECT_FALSE(AVC::ValidateGroupConfig(cfg).ok());
}

// 验证：周期分配模式的总无功命令按基础策略直接分配，不依赖电压比例参数。
TEST(AvcControlTest, PeriodicAllocationQTotalCommandAllocatesDirectly) {
  auto cfg = MakeBaseConfig();
  cfg.clear_voltage_cmd();
  cfg.set_control_mode(AGVC::kPeriodicAllocation<AVCProto::ControlMode>);
  cfg.set_calculation_execution_period_seconds(1.0);
  cfg.set_command_control_period_seconds(4.0);
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  AGVC::WeightedStrategy strategy;
  auto out = AVC::ComputeControlOutput(cfg, MakeQTotalInput(60.0, {10.0, 20.0}), strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 60.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[0]), 30.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[1]), 30.0, 1e-6);
}

// 验证：目标电压模式在超出死区时按电压偏差线性换算总无功目标并分配到成员。
TEST(AvcControlTest, VoltageModeComputesReactiveTargetFromVoltageError) {
  auto cfg = MakeBaseConfig();
  AGVC::WeightedStrategy strategy;
  auto input = MakeVoltageInput(1.00, 0.90, {0.0, 0.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_TRUE(out->hasVoltageError);
  EXPECT_NEAR(LegacyValue(out->voltageError), 0.10, 1e-6);
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 10.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 10.0, 1e-6);
  ASSERT_EQ(out->memberTargetQKvar.size(), 2u);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[0]), 5.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[1]), 5.0, 1e-6);
}

// 验证：目标电压模式的电压输入按 value*scale+offset 换算为工程量。
TEST(AvcControlTest, VoltageModeUsesScaledVoltageInputs) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_voltage_cmd()->set_scale(0.1);
  cfg.mutable_voltage_cmd()->set_offset(0.8);
  cfg.mutable_voltage_meas()->set_scale(0.1);
  cfg.mutable_voltage_meas()->set_offset(0.8);

  AGVC::WeightedStrategy strategy;
  auto input = MakeVoltageInput(2.0, 1.0, {0.0, 0.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->voltageError), 0.1, 1e-6);
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 10.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 10.0, 1e-6);
}

// 验证：目标电压模式在死区内保持当前总无功实测，不继续推动总无功目标变化。
TEST(AvcControlTest, VoltageModeKeepsCurrentReactiveWhenInsideDeadband) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_voltage_control()->set_deadband(0.05);
  AGVC::WeightedStrategy strategy;
  auto input = MakeVoltageInput(1.00, 0.98, {10.0, 20.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->totalQMeasKvar), 30.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 30.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 30.0, 1e-6);
}

// 验证：总无功绝对值命令直接作为总无功目标参与分配。
TEST(AvcControlTest, QTotalAbsoluteCommandAllocatesDirectly) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(60.0, {10.0, 20.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 60.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 60.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->totalQErrorKvar), 30.0, 1e-6);
}

// 验证：DELTA_BASE_LAST_TARGET 使用上一轮期望总无功目标值作为基准。
TEST(AvcControlTest, QTotalDeltaBaseLastTargetUsesDesiredTarget) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_q_total_cmd()->set_delta_base(AVCProto::DELTA_BASE_LAST_TARGET);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(5.0, {10.0, 10.0});
  input.hasLastDesiredTotalQKvar = true;
  input.lastDesiredTotalQKvar = DecimalValue("50");

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 55.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 55.0, 1e-6);
}

// 验证：DELTA_BASE_CURRENT_MEAS 使用当前总无功实测作为总无功增量基准。
TEST(AvcControlTest, QTotalDeltaBaseCurrentMeasUsesMeasuredTotal) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_q_total_cmd()->set_delta_base(AVCProto::DELTA_BASE_CURRENT_MEAS);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(5.0, {10.0, 10.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->totalQMeasKvar), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 25.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 25.0, 1e-6);
}

// 验证：总无功增量命令只按 value*scale 换算，不叠加 offset。
TEST(AvcControlTest, QTotalDeltaCommandUsesScaleWithoutOffset) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_scale(2.0);
  cfg.mutable_q_total_cmd()->mutable_signal()->set_offset(5.0);
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_q_total_cmd()->set_delta_base(AVCProto::DELTA_BASE_CURRENT_MEAS);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(3.0, {10.0, 10.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->totalQMeasKvar), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 26.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 26.0, 1e-6);
}

// 验证：DELTA_BASE_BASE_TAG 使用同组 conn_id 下的 base_tag 当前值作为总无功增量基准。
TEST(AvcControlTest, QTotalDeltaBaseBaseTagUsesBaseTag) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_q_total_cmd()->set_delta_base(AVCProto::DELTA_BASE_BASE_TAG);
  cfg.mutable_q_total_cmd()->set_base_tag("BASE_Q");

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(5.0, {0.0, 0.0});
  input.baseRawByTag.emplace("BASE_Q", DecimalValue("30"));

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 35.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 35.0, 1e-6);
}

// 验证：成员设定为 DELTA/LAST_TARGET 时发布工程量增量值。
TEST(AvcControlTest, MemberDeltaBaseLastTargetPublishesDelta) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(0)->mutable_q_set()->set_delta_base(AVCProto::DELTA_BASE_LAST_TARGET);
  cfg.mutable_members(1)->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(1)->mutable_q_set()->set_delta_base(AVCProto::DELTA_BASE_LAST_TARGET);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(40.0, {10.0, 10.0});
  input.hasLastMemberTargetQKvar = {true, true};
  input.lastMemberTargetQKvar = {DecimalValue("15"), DecimalValue("15")};

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberPublishKvar.size(), 2u);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[0]), 5.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[1]), 5.0, 1e-6);
}

// 验证：成员设定为 DELTA/CURRENT_MEAS 时，以该成员当前无功实测作为增量基准。
TEST(AvcControlTest, MemberDeltaBaseCurrentMeasPublishesDeltaAgainstMemberMeas) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(0)->mutable_q_set()->set_delta_base(AVCProto::DELTA_BASE_CURRENT_MEAS);
  cfg.mutable_members(1)->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_DELTA);
  cfg.mutable_members(1)->mutable_q_set()->set_delta_base(AVCProto::DELTA_BASE_CURRENT_MEAS);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(40.0, {10.0, 10.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberPublishKvar.size(), 2u);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[0]), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[1]), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[0]), 10.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[1]), 10.0, 1e-6);
}

// 验证：成员无功设定发布值使用工程量口径，不因输出 SignalSpec 的 scale/offset 被反向换算。
TEST(AvcControlTest, MemberSetpointPublishesEngineeringValueWithoutReverseScale) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->mutable_q_set()->mutable_signal()->set_scale(2.0);
  cfg.mutable_members(0)->mutable_q_set()->mutable_signal()->set_offset(5.0);
  cfg.mutable_members(1)->mutable_q_set()->mutable_signal()->set_scale(2.0);
  cfg.mutable_members(1)->mutable_q_set()->mutable_signal()->set_offset(5.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(40.0, {0.0, 0.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  ASSERT_EQ(out->memberPublishKvar.size(), 2u);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[0]), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberPublishKvar[1]), 20.0, 1e-6);
}

// 验证：成员总无功能力受限时先把总无功目标钳制在当前能力范围内。
TEST(AvcControlTest, AllocationClampsDesiredTargetWhenMembersSaturated) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->set_q_max_kvar(10.0);
  cfg.mutable_members(1)->set_q_max_kvar(10.0);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(50.0, {0.0, 0.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->desiredTotalQKvar), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->actualTargetQKvar), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->unallocatedQKvar), 0.0, 1e-6);
}

// 验证：不可控成员作为被动无功参与总无功实测和动态上下限计算，但不参与分配。
TEST(AvcControlTest, UncontrollableMemberActsAsPassiveReactiveOutput) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_q_total_cmd()->mutable_signal()->set_tag("Q_CMD");
  cfg.mutable_q_total_cmd()->mutable_signal()->set_unit("kVar");
  cfg.mutable_q_total_cmd()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  cfg.mutable_members(0)->set_controllable(false);

  AGVC::WeightedStrategy strategy;
  auto input = MakeQTotalInput(60.0, {20.0, 0.0});

  auto out = AVC::ComputeControlOutput(cfg, input, strategy);
  ASSERT_TRUE(out.has_value());
  EXPECT_NEAR(LegacyValue(out->passiveQKvar), 20.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->targetControllableQKvar), 40.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out->memberTargetQKvar[1]), 40.0, 1e-6);
}

// 验证：默认上下限点按当前控制口径计算，缺测的不可控成员按 0 参与动态上下限并置 BAD 质量。
TEST(AvcControlTest, DefaultPointOutputUsesZeroFallbackForMissingUncontrollableMember) {
  auto cfg = MakeBaseConfig();
  cfg.mutable_members(0)->set_controllable(false);
  cfg.mutable_members(1)->set_q_min_kvar(10.0);
  cfg.mutable_members(1)->set_q_max_kvar(80.0);

  AVC::ControlInput input;
  input.hasMemberQMeasRaw = {false, false};
  input.memberQMeasRaw = {DecimalValue("0"), DecimalValue("0")};

  const auto out = AVC::ComputeDefaultPointOutput(cfg, input);
  EXPECT_NEAR(LegacyValue(out.theoreticalLowerQKvar), 10.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out.theoreticalUpperQKvar), 80.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out.dynamicLowerQKvar), 10.0, 1e-6);
  EXPECT_NEAR(LegacyValue(out.dynamicUpperQKvar), 80.0, 1e-6);
  EXPECT_EQ(out.dynamicQuality, DataCenterProto::QUALITY_BAD);
}
