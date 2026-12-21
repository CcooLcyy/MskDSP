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
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "CellularDialer.h"
#include "CellularIndicator.hpp"
#include "CellularSim.hpp"
#include "CellularTransport.hpp"
#include "DialPolicy.hpp"
#include "PppMonitor.hpp"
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

// 逐个试完 SA、NSA 和 LTE 后，按固定间隔开启新一轮。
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
  EXPECT_EQ(policy.Fail(FailureKind::LinkLost), 0s);
  EXPECT_EQ(policy.mode(), Proto::MODE_NSA);
  EXPECT_EQ(policy.Fail(FailureKind::Network), seconds(2));
  EXPECT_EQ(policy.mode(), Proto::MODE_LTE);
}

// 长时间找不到设备也按秒检查，启动组件失败单独限频，均不切换制式。
TEST(CellularDialerPolicy, KeepsCheckingLocallyWithoutBackoff) {
  DialPolicy policy;
  policy.Fail(FailureKind::Network);
  for (int i = 0; i < 120; ++i) {
    EXPECT_EQ(policy.Fail(FailureKind::Local), 1s);
  }
  EXPECT_EQ(policy.Fail(FailureKind::PppStartup), 2s);
  EXPECT_EQ(policy.Fail(FailureKind::Local), 1s);
  EXPECT_EQ(policy.mode(), Proto::MODE_NSA);
}

// 多轮网络失败不累积等待时间，恢复后的本地检测和掉线重拨也不受影响。
TEST(CellularDialerPolicy, KeepsNetworkCyclesIndependentOfDetection) {
  DialPolicy policy;
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(policy.Fail(FailureKind::Network), 2s);
    EXPECT_EQ(policy.Fail(FailureKind::Network), 2s);
    EXPECT_EQ(policy.mode(), Proto::MODE_LTE);
    EXPECT_EQ(policy.Fail(FailureKind::Local), 1s);
    EXPECT_EQ(policy.Fail(FailureKind::LinkLost), 0s);
    EXPECT_EQ(policy.Fail(FailureKind::Network), 5s);
  }
}

// 周期从发起查询算起，命令耗时超过周期时不再额外等待或累计补发次数。
TEST(CellularDialerPolicy, SubtractsTimeSpentChecking) {
  const auto start = steady_clock::time_point{};
  EXPECT_EQ(CellularDialer::kStatusPoll, 1s);
  EXPECT_EQ(CellularDialer::kAddressPoll, 250ms);
  EXPECT_EQ(CellularDialer::kOnlinePoll, 500ms);
  EXPECT_EQ(CellularDialer::RemainingWait(start + 1s, start + 150ms), 850ms);
  EXPECT_EQ(CellularDialer::RemainingWait(start + 1s, start + 1s), 0ms);
  EXPECT_EQ(CellularDialer::RemainingWait(start + 1s, start + 4s), 0ms);
}

// 注册、激活或拨号返回 SIM 错误时能直接识别，普通网络错误和通信超时不推断为无卡。
TEST(CellularDialerAt, DistinguishesSimFailuresFromRegistrationAndTransportErrors) {
  for (const auto *code : {"10", "11", "12", "13", "14", "15", "16", "17", "18"}) {
    const auto problem = CellularDialer::SimProblemIn(AtResponse{.errorCode = code});
    ASSERT_TRUE(problem) << code;
    EXPECT_EQ(problem->code, code);
    EXPECT_FALSE(problem->reason.empty());
  }
  for (const auto *code : {"", "30", "100", "AT_TIMEOUT", "AT_IO_ERROR", "+CMS ERROR: 10"}) {
    EXPECT_FALSE(CellularDialer::SimProblemIn(AtResponse{.errorCode = code})) << code;
  }
  const auto registered = AtResponse{.ok = true, .text = "+CEREG: 0,1"};
  EXPECT_FALSE(CellularDialer::SimProblemIn(registered));
  const auto removed = AtResponse{.ok = true, .text = "+CPIN: NOT READY\n+CEREG: 0,1"};
  const auto problem = CellularDialer::SimProblemIn(removed);
  ASSERT_TRUE(problem);
  EXPECT_EQ(problem->code, "SIM_NOT_READY");
}

// 即便命令以 ERROR 收尾也处理夹带的拔卡通知，单独的 READY 不能抵消失败或超时。
TEST(CellularDialerAt, RecognizesSimNotificationsInFailedCommands) {
  const auto removed = CellularDialer::SimProblemIn(AtResponse{.text = "+CPIN: NOT READY", .errorCode = "ERROR"});
  ASSERT_TRUE(removed);
  EXPECT_EQ(removed->code, "SIM_NOT_READY");
  const auto locked = CellularDialer::SimProblemIn(AtResponse{.text = "+CPIN: SIM PIN", .errorCode = "30"});
  ASSERT_TRUE(locked);
  EXPECT_EQ(locked->code, "SIM_PIN");
  EXPECT_FALSE(CellularDialer::SimProblemIn(AtResponse{.text = "+CPIN: READY", .errorCode = "AT_TIMEOUT"}, true));
  EXPECT_FALSE(CellularDialer::SimProblemIn(AtResponse{.errorCode = "AT_TIMEOUT"}, true));
}

// 注册查询的单次超时不重启窗口，最后一秒仍受总时限约束，SIM 恢复后才开新窗口。
TEST(CellularDialerAt, KeepsRegistrationDeadlineAcrossCommandTimeouts) {
  using CellularDialer::RegistrationWindow;
  const auto start = steady_clock::time_point{};
  RegistrationWindow window(start);
  EXPECT_EQ(window.QueryTimeout(start), 3s);
  EXPECT_EQ(window.QueryTimeout(start + 44s), 1s);
  EXPECT_EQ(window.QueryTimeout(start + 45s), 0ms);
  EXPECT_EQ(window.QueryTimeout(start + 46s), 0ms);
  window = RegistrationWindow(start + 50s);
  EXPECT_EQ(window.QueryTimeout(start + 50s), 3s);
}

// 激活超时仍允许回读，附加信息查询超时也不阻断后续步骤，通道错误和 SIM 故障则中止。
TEST(CellularDialerAt, AllowsReadbackAfterTimeoutOnlyOnUsableChannel) {
  EXPECT_FALSE(CellularDialer::MustStopAtSequence(AtResponse{.errorCode = "AT_TIMEOUT"}));
  EXPECT_FALSE(CellularDialer::MustStopAtSequence(AtResponse{.errorCode = "30"}));
  EXPECT_TRUE(CellularDialer::MustStopAtSequence(AtResponse{.errorCode = "AT_PORT_CLOSED"}));
  EXPECT_TRUE(CellularDialer::MustStopAtSequence(AtResponse{.errorCode = "AT_IO_ERROR"}));
  EXPECT_TRUE(CellularDialer::MustStopAtSequence(AtResponse{.errorCode = "14"}));
  EXPECT_TRUE(CellularDialer::MustStopAtSequence(AtResponse{.ok = true, .text = "+CPIN: NOT READY"}));
}

// 仅明确的 READY 允许继续，拒绝混入冲突通知、空回包和不认识的状态。
TEST(CellularDialerAt, RequiresUnambiguousPinReadiness) {
  const auto check = [](std::string text) {
    return CellularDialer::SimProblemIn(AtResponse{.ok = true, .text = std::move(text)}, true);
  };
  EXPECT_FALSE(check(" +CPIN: READY \r\n+CPIN: READY"));
  for (const auto &[reply, expected] : {
           std::pair{"", "SIM_STATUS_UNKNOWN"}, {"+CPIN: UNKNOWN", "SIM_STATUS_UNKNOWN"},
           {"+CPIN: SIM PIN", "SIM_PIN"}, {"+CPIN: SIM PUK", "SIM_PUK"},
           {"+CPIN: SIM PIN2", "SIM_PIN2"}, {"+CPIN: SIM PUK2", "SIM_PUK2"},
           {"+CPIN: READY\n+CPIN: NOT READY", "SIM_STATE_CONFLICT"},
           {"+CPIN: NOT READY\n+CPIN: READY", "SIM_STATE_CONFLICT"}}) {
    const auto issue = check(reply);
    ASSERT_TRUE(issue) << reply;
    EXPECT_EQ(issue->code, expected);
  }
  const auto failed = CellularDialer::SimProblemIn(AtResponse{.text = "+CPIN: READY", .errorCode = "10"}, true);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->code, "10");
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

  void Reply(std::string_view reply) const {
    EXPECT_EQ(::write(master_, reply.data(), reply.size()), static_cast<ssize_t>(reply.size()));
  }

  void ReplyOk() const { Reply("\r\nOK\r\n"); }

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
  const auto start = steady_clock::now();
  std::jthread command([&](std::stop_token stop) { response = at_.PrepareDialing(port_, cooldown, stop); });
  ASSERT_EQ(ReadFrame(3), "AT\r");
  command.join();
  EXPECT_GE(steady_clock::now() - start, 1s);
  EXPECT_LT(steady_clock::now() - start, 2500ms);
  EXPECT_EQ(response.errorCode, "AT_TIMEOUT");
  EXPECT_TRUE(cooldown.CanSend(port_.usbInstance, steady_clock::now()));
  EXPECT_FALSE(HasCommand());
}

// 无卡、卡忙、重插就绪在同一串口顺序查询，等待期间没有重复初始化或写 SIM 设置。
TEST_F(CellularDialerSerialTest, PollsOnlyPinUntilTheCardIsReady) {
  std::vector<std::string> issues;
  AtResponse response;
  std::jthread command([&](std::stop_token stop) {
    response = at_.WaitForSim(stop, [] { return true; }, [&](const AtResponse &issue) {
      issues.push_back(issue.errorCode);
    });
  });
  ASSERT_EQ(ReadFrame(9), "AT+CPIN?\r");
  const auto first = steady_clock::now();
  Reply("\r\n+CME ERROR: 10\r\n");
  ASSERT_EQ(ReadFrame(9), "AT+CPIN?\r");
  EXPECT_GE(steady_clock::now() - first, 900ms);
  Reply("\r\n+CME ERROR: 14\r\n");
  ASSERT_EQ(ReadFrame(9), "AT+CPIN?\r");
  Reply("\r\n+CPIN: READY\r\nOK\r\n");
  command.join();
  EXPECT_TRUE(response.ok) << response.error;
  EXPECT_EQ(issues, (std::vector<std::string>{"10", "14"}));
  EXPECT_FALSE(HasCommand());
}

// CPIN 可等待超过通用的三秒超时，未收到最终应答前不补发另一条命令。
TEST_F(CellularDialerSerialTest, WaitsForSlowSimWithoutOverlappingQueries) {
  AtResponse response;
  std::jthread command([&](std::stop_token stop) {
    response = at_.WaitForSim(stop, [] { return true; }, [](const AtResponse &) {});
  });
  ASSERT_EQ(ReadFrame(9), "AT+CPIN?\r");
  std::this_thread::sleep_for(3200ms);
  EXPECT_FALSE(HasCommand());
  Reply("\r\n+CPIN: READY\r\nOK\r\n");
  command.join();
  EXPECT_TRUE(response.ok) << response.error;
}

// SIM 等待被取消后及时退出，设备或串口归属变化时不继续发指令。
TEST_F(CellularDialerSerialTest, CancelsPinRetryAndChecksPortOwnership) {
  std::promise<void> firstIssue;
  auto waiting = firstIssue.get_future();
  AtResponse response;
  std::jthread command([&](std::stop_token stop) {
    response = at_.WaitForSim(stop, [] { return true; }, [&](const AtResponse &) { firstIssue.set_value(); });
  });
  ASSERT_EQ(ReadFrame(9), "AT+CPIN?\r");
  Reply("\r\n+CPIN: SIM PIN\r\nOK\r\n");
  ASSERT_EQ(waiting.wait_for(2s), std::future_status::ready);
  command.request_stop();
  command.join();
  EXPECT_EQ(response.errorCode, "AT_CANCELLED");
  const auto lost = at_.WaitForSim({}, [] { return false; }, [](const AtResponse &) {});
  EXPECT_EQ(lost.errorCode, "AT_PORT_BUSY");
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

// 第一次检查后出现 PPP 占用或 USB 变化时，静默期结束也不得清空接收缓冲区或发送逃逸命令。
TEST_F(CellularDialerSerialTest, ChecksOwnershipAgainBeforeEscape) {
  at_.Close();
  const int observer = ::open(port_.node.c_str(), O_RDONLY | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
  ASSERT_GE(observer, 0);
  std::string error;
  ASSERT_TRUE(at_.Open(port_.node, error)) << error;
  int checks = 0;
  bool wrote = false;
  const auto response = at_.EscapeToCommandMode({}, [&] {
    if (++checks == 1) {
      Reply("preserved");
      return true;
    }
    return false;
  }, [&] { wrote = true; });
  EXPECT_FALSE(response.ok);
  EXPECT_EQ(response.errorCode, "AT_RECOVERY_UNSAFE");
  EXPECT_FALSE(wrote);
  EXPECT_FALSE(HasCommand());
  char input[16]{};
  EXPECT_EQ(::read(observer, input, sizeof(input)), 9);
  EXPECT_EQ(std::string_view(input, 9), "preserved");
  ::close(observer);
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

class CellularPppMonitorTest : public testing::Test {
protected:
  struct FakePpp {
    bool running{true};
    std::optional<std::string> address{"10.0.0.1"};
    std::optional<bool> probeResult;
    int probeCalls{0};
    bool pending{false};

    bool IsRunning() const { return running; }
    std::optional<std::string> Ipv4() const { return running ? address : std::nullopt; }
    void CancelProbe() { pending = false; }
    std::optional<bool> ProbePeer(const std::string &, uint16_t, std::stop_token) {
      ++probeCalls;
      pending = !probeResult.has_value();
      return probeResult;
    }
  };

  void SetUp() override {
    config_.set_probe_address("10.0.0.2");
    config_.set_probe_port(10000);
    status_.set_ipv4(*ppp_.address);
    status_.set_peer_status(Proto::PEER_NOT_CHECKED);
  }

  using Result = CellularDialer::PppMonitor::Result;
  Result Tick() {
    const auto result = monitor_.Check(ppp_, config_, status_, {}, now_);
    now_ += CellularDialer::kOnlinePoll;
    return result;
  }

  FakePpp ppp_;
  Proto::DialerConfig config_;
  Proto::DialerStatus status_;
  CellularDialer::PppMonitor monitor_;
  steady_clock::time_point now_{};
};

// 探测尚未返回时先检查子进程，退出后立即报告断链，不再调用探测。
TEST_F(CellularPppMonitorTest, DetectsExitWhilePeerProbeIsPending) {
  EXPECT_EQ(Tick(), Result::Online);
  ASSERT_TRUE(ppp_.pending);
  ppp_.running = false;
  EXPECT_EQ(Tick(), Result::Exited);
  EXPECT_FALSE(ppp_.pending);
  EXPECT_EQ(ppp_.probeCalls, 1);
}

// 一次丢址可恢复，换址后作废旧探测，连续两次丢址才结束当前链路。
TEST_F(CellularPppMonitorTest, RequiresConsecutiveMissingAddresses) {
  ppp_.probeResult = true;
  EXPECT_EQ(Tick(), Result::Online);
  ASSERT_EQ(status_.peer_status(), Proto::PEER_REACHABLE);
  ppp_.address.reset();
  EXPECT_EQ(Tick(), Result::Confirming);
  ppp_.address = "10.0.0.3";
  ppp_.probeResult.reset();
  EXPECT_EQ(Tick(), Result::Online);
  EXPECT_EQ(status_.ipv4(), "10.0.0.3");
  EXPECT_EQ(status_.peer_status(), Proto::PEER_NOT_CHECKED);
  ASSERT_TRUE(ppp_.pending);
  ppp_.address.reset();
  EXPECT_EQ(Tick(), Result::Confirming);
  EXPECT_FALSE(ppp_.pending);
  EXPECT_EQ(Tick(), Result::AddressLost);
}

// 探测失败仅改变诊断，等待下一次探测期间仍持续在线。
TEST_F(CellularPppMonitorTest, KeepsLinkUpWhenPeerIsUnreachable) {
  ppp_.probeResult = false;
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(Tick(), Result::Online);
  }
  EXPECT_EQ(ppp_.probeCalls, 1);
  EXPECT_EQ(Tick(), Result::Online);
  EXPECT_EQ(ppp_.probeCalls, 2);
  EXPECT_EQ(status_.peer_status(), Proto::PEER_UNREACHABLE);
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
