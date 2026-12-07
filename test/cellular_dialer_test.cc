#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "CellularIndicator.hpp"
#include "DialPolicy.hpp"

namespace {
namespace Proto = CellularDialerProto;
using CellularDialer::CellularIndicator;
using CellularDialer::DialPolicy;
using CellularDialer::FailureKind;
using IndicatorState = CellularIndicator::State;
using std::chrono::seconds;

// 逐个试完 SA、NSA 和 LTE 后，再退避并开启新一轮。
TEST(CellularDialerPolicy, FallsBackInOrderAndRestartsCycle) {
  DialPolicy policy;
  EXPECT_EQ(policy.mode(), Proto::MODE_SA);
  EXPECT_EQ(policy.Fail(FailureKind::Network), seconds(2));
  EXPECT_EQ(policy.mode(), Proto::MODE_NSA);
  EXPECT_EQ(policy.Fail(FailureKind::Network), seconds(2));
  EXPECT_EQ(policy.mode(), Proto::MODE_LTE);
  EXPECT_EQ(policy.Fail(FailureKind::Network), seconds(5));
  EXPECT_EQ(policy.mode(), Proto::MODE_SA);
}

// 运行中掉线先保留当前制式重拨，后续网络失败才继续回落。
TEST(CellularDialerPolicy, ReconnectsOnCurrentModeBeforeFallback) {
  DialPolicy policy;
  policy.Fail(FailureKind::Network);
  policy.Connected();
  EXPECT_EQ(policy.Fail(FailureKind::LinkLost), seconds(2));
  EXPECT_EQ(policy.mode(), Proto::MODE_NSA);
  EXPECT_EQ(policy.Fail(FailureKind::Network), seconds(2));
  EXPECT_EQ(policy.mode(), Proto::MODE_LTE);
}

// 本地错误留在当前制式，重试延时有上限。
TEST(CellularDialerPolicy, KeepsModeAndCapsBackoffForLocalFailures) {
  DialPolicy policy;
  policy.Fail(FailureKind::Network);
  EXPECT_EQ(policy.Fail(FailureKind::Local), seconds(5));
  EXPECT_EQ(policy.Fail(FailureKind::Local), seconds(10));
  seconds delay{};
  for (int i = 0; i < 8; ++i) {
    delay = policy.Fail(FailureKind::Local);
  }
  EXPECT_EQ(delay, seconds(60));
  EXPECT_EQ(policy.mode(), Proto::MODE_NSA);
}

// 恢复在线后清除退避累计，保留最后成功的制式。
TEST(CellularDialerPolicy, ClearsBackoffAfterConnecting) {
  DialPolicy policy;
  policy.Fail(FailureKind::Network);
  policy.Fail(FailureKind::Network);
  policy.Fail(FailureKind::Local);
  policy.Fail(FailureKind::Local);
  policy.Connected();
  EXPECT_EQ(policy.mode(), Proto::MODE_LTE);
  EXPECT_EQ(policy.Fail(FailureKind::Local), seconds(5));
}

// 允许默认禁用或只配置 APN，启用需要有效 APN，探测参数应成对提供。
TEST(CellularDialerConfig, ValidatesApnAndOptionalProbe) {
  Proto::DialerConfig config;
  EXPECT_TRUE(CellularDialer::ValidateConfig(config).empty());

  config.set_enabled(true);
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
  config.set_apn("dispatch.example");
  EXPECT_TRUE(CellularDialer::ValidateConfig(config).empty());
  config.set_probe_address("10.0.0.3");
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
  config.set_probe_port(2404);
  EXPECT_TRUE(CellularDialer::ValidateConfig(config).empty());
  config.set_probe_port(65536);
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
}

// 拒绝能打断 AT 参数的字符，以及不适用于目标端点的地址。
TEST(CellularDialerConfig, RejectsMalformedAtArgumentsAndProbeAddresses) {
  Proto::DialerConfig config;
  config.set_apn("dispatch\"\rAT");
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
  config.set_apn("dispatch");
  config.set_probe_port(2404);
  config.set_probe_address("0.0.0.0");
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
  config.set_probe_address("239.0.0.2");
  EXPECT_FALSE(CellularDialer::ValidateConfig(config).empty());
}

// NSA 的 LTE 锚点注册满足拨号前置条件，实际制式由小区响应判定。
TEST(CellularDialerAt, SeparatesServingCellFromRegistration) {
  EXPECT_EQ(CellularDialer::ParseServingMode(
                "+QENG: \"servingcell\",\"CONNECT\"\r\n+QENG: \"LTE\",460,1\r\n+QENG: \"NR5G-NSA\",460,1"),
            Proto::MODE_NSA);
  EXPECT_EQ(CellularDialer::ParseServingMode("+QENG: \"servingcell\",\"NOCONN\",\"NR5G-SA\",\"TDD\""),
            Proto::MODE_SA);
  EXPECT_EQ(CellularDialer::ParseServingMode("+QENG: \"servingcell\",\"NOCONN\",\"LTE\",\"TDD\""),
            Proto::MODE_LTE);
  EXPECT_EQ(CellularDialer::ParseServingMode("+QENG: \"servingcell\",\"SEARCH\""),
            Proto::MODE_UNSPECIFIED);
  EXPECT_EQ(CellularDialer::ParseRegistration("+CEREG: 0,5\r\nOK", "+CEREG:"), true);
  EXPECT_EQ(CellularDialer::ParseRegistration("+C5GREG: 0,1\r\nOK", "+C5GREG:"), true);
  EXPECT_EQ(CellularDialer::ParseRegistration("+CEREG: 0,3\r\nOK", "+CEREG:"), false);
  EXPECT_EQ(CellularDialer::ParseRegistration("OK", "+CEREG:"), std::nullopt);
}

// 多上下文回包中，只按 CID 1 判断激活状态。
TEST(CellularDialerAt, ReadsCid1ActivityFromMultiContextResponse) {
  EXPECT_EQ(CellularDialer::ParseCid1Active("\r\n+CGACT: 2,0\r\n+CGACT: 1,1\r\n\r\nOK\r\n"), true);
  EXPECT_EQ(CellularDialer::ParseCid1Active("\r\n+CGACT: 1,0\r\n+CGACT: 2,1\r\n\r\nOK\r\n"), false);
}

// CID 1 缺失或状态无效时，不能用其他上下文的状态代替。
TEST(CellularDialerAt, LeavesCid1ActivityUnknownForMissingOrInvalidState) {
  EXPECT_EQ(CellularDialer::ParseCid1Active("\r\n+CGACT: 10,1\r\n+CGACT: 2,1\r\n\r\nOK\r\n"), std::nullopt);
  EXPECT_EQ(CellularDialer::ParseCid1Active("\r\n+CGACT: 1,2\r\n+CGACT: 2,1\r\n\r\nOK\r\n"), std::nullopt);
}

// CSQ 的未知值不显示为有效信号，合法值转为 dBm。
TEST(CellularDialerAt, ParsesOnlyValidSignalSamples) {
  EXPECT_EQ(CellularDialer::ParseSignalDbm("+CSQ: 22,99\r\nOK"), -69);
  EXPECT_EQ(CellularDialer::ParseSignalDbm("+CSQ: 99,99\r\nOK"), std::nullopt);
}

// 专网探测短时失败的保留上一结果，多次失败只改变诊断状态。
TEST(CellularDialerAt, RequiresRepeatFailuresBeforeReportingPeerUnreachable) {
  CellularDialer::PeerMonitor monitor;
  EXPECT_EQ(monitor.Observe(false), Proto::PEER_NOT_CHECKED);
  EXPECT_EQ(monitor.Observe(false), Proto::PEER_UNREACHABLE);
  EXPECT_EQ(monitor.Observe(true), Proto::PEER_REACHABLE);
  EXPECT_EQ(monitor.Observe(false), Proto::PEER_REACHABLE);
}

std::string ReadIndicatorCommand(const std::filesystem::path &path) {
  std::ifstream input(path);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// 拨号、取址、断链和停止使用现场对应的 GPIO 指令，连续相同状态不重复写入。
TEST(CellularDialerIndicator, FollowsLinkState) {
  const std::filesystem::path path = "cellular-indicator-link-state";
  ASSERT_TRUE(std::ofstream(path).good());
  CellularIndicator indicator(path);

  indicator.Show(IndicatorState::Off);
  EXPECT_EQ(ReadIndicatorCommand(path), "");
  indicator.Show(IndicatorState::WaitingForIpv4);
  EXPECT_EQ(ReadIndicatorCommand(path), "out 14 0\n");
  indicator.Show(IndicatorState::Ipv4Ready);
  EXPECT_EQ(ReadIndicatorCommand(path), "out 15 0\n");

  std::ofstream(path) << "保留";
  indicator.Show(IndicatorState::Ipv4Ready);
  EXPECT_EQ(ReadIndicatorCommand(path), "保留");
  indicator.Show(IndicatorState::WaitingForIpv4);
  EXPECT_EQ(ReadIndicatorCommand(path), "out 14 0\n");
  indicator.Show(IndicatorState::Off);
  EXPECT_EQ(ReadIndicatorCommand(path), "out 14 1\n");
  std::filesystem::remove(path);
}

// 缺少 GPIO 节点时不会创建文件，节点出现后可以继续应用相同指示状态。
TEST(CellularDialerIndicator, RetriesAfterMissingNode) {
  const std::filesystem::path path = "cellular-indicator-late-device";
  std::filesystem::remove(path);
  CellularIndicator indicator(path);
  indicator.Show(IndicatorState::WaitingForIpv4);
  EXPECT_FALSE(std::filesystem::exists(path));

  ASSERT_TRUE(std::ofstream(path).good());
  indicator.Show(IndicatorState::WaitingForIpv4);
  EXPECT_EQ(ReadIndicatorCommand(path), "out 14 0\n");
  std::filesystem::remove(path);
}
}  // namespace
