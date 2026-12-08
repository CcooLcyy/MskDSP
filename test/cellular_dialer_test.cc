#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#include "CellularDialer.h"
#include "CellularIndicator.hpp"
#include "CellularTransport.hpp"
#include "DialPolicy.hpp"
#include "mskdsp/ConfigDatabase.h"

namespace {
namespace Proto = CellularDialerProto;
using CellularDialer::AtPort;
using CellularDialer::AtRecoveryCooldown;
using CellularDialer::AtResponse;
using CellularDialer::CellularIndicator;
using CellularDialer::DialPolicy;
using CellularDialer::FailureKind;
using CellularDialer::ModemPort;
using IndicatorState = CellularIndicator::State;
using std::chrono::steady_clock;
using std::chrono::seconds;
using namespace std::chrono_literals;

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

class CellularDialerConfigPersistenceTest : public testing::Test {
protected:
  void SetUp() override {
    originalPath_ = std::filesystem::current_path();
    auto pattern = (std::filesystem::temp_directory_path() / "mskdsp-cellular-config-XXXXXX").string();
    const auto directory = ::mkdtemp(pattern.data());
    ASSERT_NE(directory, nullptr);
    tempPath_ = directory;
    std::filesystem::current_path(tempPath_);
  }

  ~CellularDialerConfigPersistenceTest() override {
    if (tempPath_.empty()) {
      return;
    }
    std::error_code error;
    std::filesystem::current_path(originalPath_, error);
    if (!error) {
      std::filesystem::remove_all(tempPath_, error);
    }
    EXPECT_FALSE(error) << error.message();
  }

  static void LoadConfig(CellularDialer::CellularDialer &module) {
    std::stop_source stopped;
    stopped.request_stop();
    module.start(stopped.get_token());
  }

private:
  std::filesystem::path originalPath_;
  std::filesystem::path tempPath_;
};

// 无配置时读取预填值不会落盘，首次保存会生成修订号，重复保存沿用该修订号。
TEST_F(CellularDialerConfigPersistenceTest, PersistsDefaultOnlyOnFirstSave) {
  CellularDialer::CellularDialer module;
  LoadConfig(module);
  const auto defaults = module.GetConfig();
  EXPECT_EQ(defaults.apn(), "cmnet");
  EXPECT_FALSE(defaults.enabled());
  EXPECT_EQ(defaults.revision(), 0u);
  EXPECT_FALSE(std::filesystem::exists(mskdsp::ConfigDatabase{}.dbPath()));

  Proto::SetConfigRequest request;
  *request.mutable_config() = defaults;
  request.set_expected_revision(defaults.revision());
  Proto::DialerConfig saved;
  ASSERT_TRUE(module.SetConfig(request, &saved).ok());
  EXPECT_EQ(saved.apn(), "cmnet");
  EXPECT_FALSE(saved.enabled());
  EXPECT_EQ(saved.revision(), 1u);

  request.set_expected_revision(saved.revision());
  Proto::DialerConfig repeated;
  ASSERT_TRUE(module.SetConfig(request, &repeated).ok());
  EXPECT_EQ(repeated.revision(), 1u);

  CellularDialer::CellularDialer reloaded;
  LoadConfig(reloaded);
  const auto restored = reloaded.GetConfig();
  EXPECT_EQ(restored.apn(), "cmnet");
  EXPECT_FALSE(restored.enabled());
  EXPECT_EQ(restored.revision(), 1u);
}

class CellularDialerSavedApnTest : public CellularDialerConfigPersistenceTest,
                                  public testing::WithParamInterface<const char *> {};

// 已保存的自定义或空 APN 按原值加载，即使是修订号为 0 的旧记录。
TEST_P(CellularDialerSavedApnTest, PreservesSavedApn) {
  Proto::DialerConfig saved;
  saved.set_apn(GetParam());
  ASSERT_TRUE(mskdsp::ConfigDatabase{}
                  .SaveBlob("CellularDialer", "dialer", saved.GetTypeName(), saved.SerializeAsString())
                  .ok());

  CellularDialer::CellularDialer module;
  LoadConfig(module);
  const auto restored = module.GetConfig();
  EXPECT_EQ(restored.apn(), saved.apn());
  EXPECT_FALSE(restored.enabled());
  EXPECT_EQ(restored.revision(), 0u);

  Proto::SetConfigRequest request;
  *request.mutable_config() = saved;
  request.set_expected_revision(0);
  Proto::DialerConfig repeated;
  ASSERT_TRUE(module.SetConfig(request, &repeated).ok());
  EXPECT_EQ(repeated.revision(), 0u);
}

INSTANTIATE_TEST_SUITE_P(SavedApns, CellularDialerSavedApnTest, testing::Values("", "dispatch.example"));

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
  const auto roaming = CellularDialer::ParseRegistration("+CEREG: 0,5\r\nOK", "+CEREG:");
  ASSERT_TRUE(roaming.has_value());
  EXPECT_TRUE(roaming->IsRegistered());
  const auto home = CellularDialer::ParseRegistration("+C5GREG: 0,1\r\nOK", "+C5GREG:");
  ASSERT_TRUE(home.has_value());
  EXPECT_TRUE(home->IsRegistered());
}

// 保留正常 AT 回包中的未注册、搜网、拒绝和有限服务状态，区分缺少有效状态的回包。
TEST(CellularDialerAt, PreservesUnregisteredStatusesForDiagnostics) {
  for (const int state : {0, 2, 3, 8}) {
    SCOPED_TRACE(state);
    const auto eps = CellularDialer::ParseRegistration("+CEREG: 0," + std::to_string(state), "+CEREG:");
    const auto fiveGs = CellularDialer::ParseRegistration("+C5GREG: 0," + std::to_string(state), "+C5GREG:");
    ASSERT_TRUE(eps.has_value());
    ASSERT_TRUE(fiveGs.has_value());
    EXPECT_EQ(eps->state, state);
    EXPECT_EQ(fiveGs->state, state);
    EXPECT_FALSE(eps->IsRegistered());
    EXPECT_FALSE(fiveGs->IsRegistered());
    EXPECT_FALSE(eps->rejection.has_value());
    EXPECT_FALSE(fiveGs->rejection.has_value());
  }
  EXPECT_EQ(CellularDialer::ParseRegistration("OK", "+CEREG:"), std::nullopt);
  EXPECT_EQ(CellularDialer::ParseRegistration("+CEREG: 2", "+CEREG:"), std::nullopt);
  EXPECT_EQ(CellularDialer::ParseRegistration("+CEREG: 0,invalid", "+CEREG:"), std::nullopt);
}

// 用 EPS 和 5GS 的协议字段位置识别拒绝原因，避免把定时器、NSSAI 或部分字段写成原因。
TEST(CellularDialerAt, ReadsRegistrationRejectionWithoutMisreadingOtherFields) {
  const auto eps = CellularDialer::ParseRegistration(
      R"(+CEREG: 5,3,"00AB","01DEADB",7,0,13,"00100001","01000111")", "+CEREG:");
  ASSERT_TRUE(eps.has_value());
  ASSERT_TRUE(eps->rejection.has_value());
  EXPECT_EQ(eps->rejection->type, 0);
  EXPECT_EQ(eps->rejection->code, 13);

  const auto fiveGs = CellularDialer::ParseRegistration("+C5GREG: 3,3,,,,,,1,27", "+C5GREG:");
  ASSERT_TRUE(fiveGs.has_value());
  ASSERT_TRUE(fiveGs->rejection.has_value());
  EXPECT_EQ(fiveGs->rejection->type, 1);
  EXPECT_EQ(fiveGs->rejection->code, 27);

  const auto ambiguous = CellularDialer::ParseRegistration(
      R"(+C5GREG: 3,3,"0001A2","0123456789",11,1,"27")", "+C5GREG:");
  ASSERT_TRUE(ambiguous.has_value());
  EXPECT_EQ(ambiguous->state, 3);
  EXPECT_FALSE(ambiguous->rejection.has_value());

  const auto malformed = CellularDialer::ParseRegistration("+CEREG: 3,3,,,,0,15 invalid", "+CEREG:");
  ASSERT_TRUE(malformed.has_value());
  EXPECT_EQ(malformed->state, 3);
  EXPECT_FALSE(malformed->rejection.has_value());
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

// 同一 USB 实例的实际逃逸写入触发冷却，热插拔后发现不同实例可立即尝试。
TEST(CellularDialerAt, LimitsEscapeForTheSameUsbInstance) {
  AtRecoveryCooldown cooldown;
  const auto now = steady_clock::time_point{};
  EXPECT_TRUE(cooldown.CanSend("usb/5", now));
  EXPECT_TRUE(cooldown.CanSend("usb/5", now + 5s));
  cooldown.Sent("usb/5", now + 5s);
  EXPECT_FALSE(cooldown.CanSend("usb/5", now + 5s));
  EXPECT_FALSE(cooldown.CanSend("usb/5", now + 64s));
  EXPECT_TRUE(cooldown.CanSend("usb/5", now + 65s));
  EXPECT_TRUE(cooldown.CanSend("usb/6", now + 6s));
}

class CellularDialerSerialTest : public testing::Test {
protected:
  void SetUp() override {
    master_ = ::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    ASSERT_GE(master_, 0);
    ASSERT_EQ(::grantpt(master_), 0);
    ASSERT_EQ(::unlockpt(master_), 0);
    char path[128];
    ASSERT_EQ(::ptsname_r(master_, path, sizeof(path)), 0);
    port_.node = path;
    port_.usbInstance = "伪串口";
    std::string error;
    ASSERT_TRUE(at_.Open(port_.node, error)) << error;
  }

  void TearDown() override {
    at_.Close();
    if (master_ >= 0) {
      ::close(master_);
    }
  }

  std::string ReadFrame(size_t size) const {
    std::string frame(size, '\0');
    size_t received = 0;
    const auto deadline = steady_clock::now() + 4s;
    while (received < size && steady_clock::now() < deadline) {
      pollfd descriptor{master_, POLLIN, 0};
      if (::poll(&descriptor, 1, 50) > 0 && (descriptor.revents & POLLIN) != 0) {
        const auto count = ::read(master_, frame.data() + received, size - received);
        if (count > 0) {
          received += static_cast<size_t>(count);
        }
      }
    }
    frame.resize(received);
    return frame;
  }

  void ReplyOk() const {
    constexpr std::string_view reply = "\r\nOK\r\n";
    EXPECT_EQ(::write(master_, reply.data(), reply.size()), static_cast<ssize_t>(reply.size()));
  }

  bool HasCommand() const {
    pollfd descriptor{master_, POLLIN, 0};
    return ::poll(&descriptor, 1, 0) > 0 && (descriptor.revents & POLLIN) != 0;
  }

  AtPort at_;
  ModemPort port_;

private:
  int master_{-1};
};

// 首条 AT 正常应答时直接进入后续流程，串口上不出现逃逸命令。
TEST_F(CellularDialerSerialTest, KeepsNormalAttentionExchange) {
  AtRecoveryCooldown cooldown;
  AtResponse response;
  std::jthread command([&](std::stop_token stop) { response = at_.PrepareDialing(port_, cooldown, stop); });
  ASSERT_EQ(ReadFrame(3), "AT\r");
  ReplyOk();
  command.join();
  EXPECT_TRUE(response.ok) << response.error;
  EXPECT_FALSE(HasCommand());
}

// 首条 AT 超时后找不到原设备实例时，返回原超时，且不开始逃逸冷却。
TEST_F(CellularDialerSerialTest, SkipsRecoveryWhenUsbInstanceCannotBeConfirmed) {
  AtRecoveryCooldown cooldown;
  AtResponse response;
  std::jthread command([&](std::stop_token stop) { response = at_.PrepareDialing(port_, cooldown, stop); });
  ASSERT_EQ(ReadFrame(3), "AT\r");
  command.join();
  EXPECT_EQ(response.errorCode, "AT_TIMEOUT");
  EXPECT_TRUE(cooldown.CanSend(port_.usbInstance, steady_clock::now()));
  EXPECT_FALSE(HasCommand());
}

// 退出数传在静默区间内仅发送三个加号，再用独立 AT 应答确认，不发送 ATH。
TEST_F(CellularDialerSerialTest, EscapesWithGuardAndVerifiesWithoutHangup) {
  const auto start = steady_clock::now();
  AtResponse response;
  int writes = 0;
  std::jthread command([&](std::stop_token stop) {
    response = at_.EscapeToCommandMode(stop, {}, [&] { ++writes; });
  });
  ASSERT_EQ(ReadFrame(3), "+++");
  EXPECT_GE(steady_clock::now() - start, 1600ms);
  ReplyOk();
  ASSERT_EQ(ReadFrame(3), "AT\r");
  EXPECT_GE(steady_clock::now() - start, 3200ms);
  ReplyOk();
  command.join();
  EXPECT_TRUE(response.ok) << response.error;
  EXPECT_EQ(writes, 1);
  EXPECT_FALSE(HasCommand());
}

// 第一次检查后出现 PPP 占用或 USB 变化时，静默期结束也不得发送逃逸命令。
TEST_F(CellularDialerSerialTest, ChecksOwnershipAgainBeforeEscape) {
  int checks = 0;
  bool wrote = false;
  const auto response = at_.EscapeToCommandMode({}, [&] { return checks++ == 0; }, [&] { wrote = true; });
  EXPECT_FALSE(response.ok);
  EXPECT_EQ(response.errorCode, "AT_RECOVERY_UNSAFE");
  EXPECT_FALSE(wrote);
  EXPECT_FALSE(HasCommand());
}

// 静默期间取消时结束恢复，串口上没有发出逃逸命令。
TEST_F(CellularDialerSerialTest, CancelsBeforeEscape) {
  AtResponse response;
  std::promise<void> checkingOwnership;
  auto checking = checkingOwnership.get_future();
  bool announced = false;
  std::jthread command([&](std::stop_token stop) {
    response = at_.EscapeToCommandMode(stop, [&] {
      if (!announced) {
        checkingOwnership.set_value();
        announced = true;
      }
      return true;
    });
  });
  ASSERT_EQ(checking.wait_for(2s), std::future_status::ready);
  command.request_stop();
  command.join();
  EXPECT_EQ(response.errorCode, "AT_CANCELLED");
  EXPECT_FALSE(HasCommand());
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
