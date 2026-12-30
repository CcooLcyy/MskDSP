#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "IEC104CommunicationMode.hpp"
#include "IEC104LibInfo.h"
#include "IEC104FrameCapture.h"
#include "IEC104TcpSession.h"
#include "ThreadUtil.hpp"

namespace IEC104 {
// 仅在测试中分开取号和提交，确定性模拟某个写者被调度器挂起。
class FrameCaptureTestPeer {
public:
  static bool Allocated(const FrameCapture& capture) { return capture.slots_ != nullptr; }
  static std::atomic_flag& Writing(FrameCapture& capture, uint64_t sequence) {
    return capture.slots_[sequence % capture.capacity_].writing;
  }
  static uint64_t Reserve(FrameCapture& capture) { return capture.latest_.fetch_add(1) + 1; }
  static void Commit(FrameCapture& capture, uint64_t sequence, uint8_t byte) {
    capture.commit(sequence, capture, IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 1>{byte}, {});
  }
};
}  // namespace IEC104

namespace {
using tcp = boost::asio::ip::tcp;

constexpr uint8_t kApduStart = 0x68;
constexpr uint8_t kUStartDtAct = 0x07;
constexpr uint8_t kUStartDtCon = 0x0B;
constexpr uint8_t kUTestFrAct = 0x43;
constexpr uint8_t kUTestFrCon = 0x83;
constexpr uint8_t kTypeIdSinglePoint = 1;
constexpr uint8_t kTypeIdSinglePointWithTime = 30;
constexpr uint8_t kTypeIdMeasuredValueShort = 13;
constexpr uint8_t kTypeIdMeasuredValueShortWithTime = 36;
constexpr uint8_t kTypeIdInterrogationCmd = 100;
constexpr uint8_t kTypeIdSingleCommand = 45;
constexpr uint8_t kTypeIdDoubleCommand = 46;
constexpr uint8_t kTypeIdSetpointShort = 50;
constexpr uint8_t kTypeIdTimeSyncCmd = 103;
constexpr uint8_t kCotActivation = 6;
constexpr uint8_t kCotActivationCon = 7;
constexpr uint8_t kCotActivationTermination = 10;
constexpr uint8_t kCotInterrogatedByStation = 20;
constexpr uint8_t kCotNegative = 0x40;
constexpr uint8_t kCotSpontaneous = 3;
constexpr uint8_t kQoiStation = 20;
constexpr uint8_t kScoSelectMask = 0x80;
constexpr uint8_t kScoValueMask = 0x01;
constexpr uint8_t kQosSelectMask = 0x80;

enum class FrameType { I, S, U };

bool WaitReadable(tcp::socket& socket, std::chrono::milliseconds timeout) {
  pollfd pfd{};
  pfd.fd = socket.native_handle();
  pfd.events = POLLIN;
  auto rc = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
  return rc > 0 && (pfd.revents & POLLIN);
}

std::vector<uint8_t> ReadApduWithTimeout(tcp::socket& socket,
                                         std::chrono::milliseconds timeout,
                                         const char* label) {
  if (!WaitReadable(socket, timeout)) {
    ADD_FAILURE() << label << " timed out after " << timeout.count() << "ms";
    return {};
  }

  std::array<uint8_t, 2> header{};
  boost::system::error_code ec;
  boost::asio::read(socket, boost::asio::buffer(header), ec);
  if (ec) {
    ADD_FAILURE() << label << " read header failed: " << ec.message();
    return {};
  }
  if (header[0] != kApduStart) {
    ADD_FAILURE() << label << " invalid start byte: " << static_cast<int>(header[0]);
    return {};
  }

  auto payload_len = static_cast<size_t>(header[1]);
  std::vector<uint8_t> apdu(2 + payload_len);
  apdu[0] = header[0];
  apdu[1] = header[1];
  if (payload_len > 0) {
    boost::asio::read(socket, boost::asio::buffer(apdu.data() + 2, payload_len), ec);
    if (ec) {
      ADD_FAILURE() << label << " read payload failed: " << ec.message();
      return {};
    }
  }
  return apdu;
}

FrameType FrameTypeOf(const std::vector<uint8_t>& apdu) {
  if (apdu.size() < 6) {
    return FrameType::U;
  }
  auto c0 = apdu[2];
  if ((c0 & 0x03) == 0x03) {
    return FrameType::U;
  }
  if (c0 == 0x01) {
    return FrameType::S;
  }
  return FrameType::I;
}

uint16_t ParseSeq(const std::vector<uint8_t>& apdu, size_t offset) {
  return static_cast<uint16_t>((static_cast<uint16_t>(apdu.at(offset + 1)) << 7) | (apdu.at(offset) >> 1));
}

void WriteSeq(std::vector<uint8_t>* out, size_t offset, uint16_t seq) {
  out->at(offset) = static_cast<uint8_t>((seq << 1) & 0xFF);
  out->at(offset + 1) = static_cast<uint8_t>((seq >> 7) & 0xFF);
}

std::vector<uint8_t> BuildUFrame(uint8_t type) {
  std::vector<uint8_t> apdu(6);
  apdu[0] = kApduStart;
  apdu[1] = 0x04;
  apdu[2] = type;
  apdu[3] = 0x00;
  apdu[4] = 0x00;
  apdu[5] = 0x00;
  return apdu;
}

std::vector<uint8_t> BuildSFrame(uint16_t recv_seq) {
  std::vector<uint8_t> apdu(6);
  apdu[0] = kApduStart;
  apdu[1] = 0x04;
  apdu[2] = 0x01;
  apdu[3] = 0x00;
  WriteSeq(&apdu, 4, recv_seq);
  return apdu;
}

std::vector<uint8_t> BuildIFrame(uint16_t send_seq, uint16_t recv_seq, const std::vector<uint8_t>& asdu) {
  std::vector<uint8_t> apdu;
  apdu.resize(6);
  apdu[0] = kApduStart;
  apdu[1] = static_cast<uint8_t>(4 + asdu.size());
  WriteSeq(&apdu, 2, send_seq);
  WriteSeq(&apdu, 4, recv_seq);
  apdu.insert(apdu.end(), asdu.begin(), asdu.end());
  return apdu;
}

std::vector<uint8_t> BuildSingleCommandAsdu(uint32_t ioa, bool value, bool select, uint8_t cause) {
  std::vector<uint8_t> asdu;
  asdu.reserve(10);
  asdu.emplace_back(kTypeIdSingleCommand);
  asdu.emplace_back(0x01);
  asdu.emplace_back(static_cast<uint8_t>(cause & 0x3F));
  asdu.emplace_back(0x00);
  asdu.emplace_back(0x01);
  asdu.emplace_back(0x00);
  asdu.emplace_back(static_cast<uint8_t>(ioa & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 8) & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 16) & 0xFF));
  uint8_t sco = value ? kScoValueMask : 0x00;
  if (select) {
    sco |= kScoSelectMask;
  }
  asdu.emplace_back(sco);
  return asdu;
}

std::vector<uint8_t> BuildDoubleCommandAsdu(uint32_t ioa, uint8_t value, bool select, uint8_t cause) {
  std::vector<uint8_t> asdu;
  asdu.reserve(10);
  asdu.emplace_back(kTypeIdDoubleCommand);
  asdu.emplace_back(0x01);
  asdu.emplace_back(static_cast<uint8_t>(cause & 0x3F));
  asdu.emplace_back(0x00);
  asdu.emplace_back(0x01);
  asdu.emplace_back(0x00);
  asdu.emplace_back(static_cast<uint8_t>(ioa & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 8) & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 16) & 0xFF));
  uint8_t dco = static_cast<uint8_t>(value & 0x03);
  if (select) {
    dco |= kScoSelectMask;
  }
  asdu.emplace_back(dco);
  return asdu;
}

std::vector<uint8_t> BuildSetpointCommandAsdu(uint32_t ioa, float value, bool select, uint8_t cause) {
  std::vector<uint8_t> asdu;
  asdu.reserve(14);
  asdu.emplace_back(kTypeIdSetpointShort);
  asdu.emplace_back(0x01);
  asdu.emplace_back(static_cast<uint8_t>(cause & 0x3F));
  asdu.emplace_back(0x00);
  asdu.emplace_back(0x01);
  asdu.emplace_back(0x00);
  asdu.emplace_back(static_cast<uint8_t>(ioa & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 8) & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((ioa >> 16) & 0xFF));
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(value));
  asdu.emplace_back(static_cast<uint8_t>(bits & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((bits >> 16) & 0xFF));
  asdu.emplace_back(static_cast<uint8_t>((bits >> 24) & 0xFF));
  uint8_t qos = 0x00;
  if (select) {
    qos |= kQosSelectMask;
  }
  asdu.emplace_back(qos);
  return asdu;
}

void ExpectSetpointConfirmation(const std::vector<uint8_t>& apdu,
                                uint8_t expected_cot,
                                bool expected_positive,
                                const std::array<uint8_t, 4>& expected_float) {
  ASSERT_EQ(FrameTypeOf(apdu), FrameType::I);
  ASSERT_GE(apdu.size(), 20u);
  EXPECT_EQ(apdu[6], kTypeIdSetpointShort);
  EXPECT_EQ(static_cast<uint8_t>(apdu[8] & 0x3F), expected_cot);
  if (expected_positive) {
    EXPECT_EQ(static_cast<uint8_t>(apdu[8] & kCotNegative), 0);
  } else {
    EXPECT_NE(static_cast<uint8_t>(apdu[8] & kCotNegative), 0);
  }
  EXPECT_EQ(static_cast<uint32_t>(apdu[12]) |
                (static_cast<uint32_t>(apdu[13]) << 8) |
                (static_cast<uint32_t>(apdu[14]) << 16),
            25089u);
  EXPECT_TRUE(std::equal(expected_float.begin(), expected_float.end(), apdu.begin() + 15));
}

std::vector<uint8_t> BuildInterrogationAsdu(uint8_t cause, uint8_t qoi) {
  return {kTypeIdInterrogationCmd,
          0x01,
          static_cast<uint8_t>(cause & 0x3F),
          0x01,
          0x01,
          0x00,
          0x00,
          0x00,
          0x00,
          qoi};
}

std::vector<uint8_t> BuildTimeSyncAsdu(uint8_t cause) {
  // 2024-01-01 00:00:00.000，使用有效的 CP56Time2a 作为固定测试输入。
  return {kTypeIdTimeSyncCmd,
          0x01,
          static_cast<uint8_t>(cause & 0x3F),
          0x01,  // OA
          0x01,  // CA low
          0x00,  // CA high
          0x00, 0x00, 0x00,  // IOA
          0x00, 0x00,  // milliseconds
          0x00,        // minute
          0x00,        // hour
          0x21,
          0x01,
          0x18};
}

struct SocketPair {
  std::shared_ptr<boost::asio::io_context> peer_io;
  tcp::socket session_socket;
  tcp::socket peer_socket;
};

SocketPair MakeConnectedSockets(boost::asio::io_context& session_io) {
  auto peer_io = std::make_shared<boost::asio::io_context>();
  tcp::acceptor acceptor(*peer_io, tcp::endpoint(tcp::v4(), 0));
  auto port = acceptor.local_endpoint().port();

  tcp::socket peer_socket(*peer_io);
  std::promise<boost::system::error_code> accept_result;
  std::jthread accept_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() {
        boost::system::error_code ec;
        acceptor.accept(peer_socket, ec);
        accept_result.set_value(ec);
      });

  tcp::socket session_socket(session_io);
  session_socket.connect(tcp::endpoint(boost::asio::ip::address_v4::loopback(), port));

  auto ec = accept_result.get_future().get();
  accept_thread.join();
  EXPECT_EQ(ec.value(), 0);

  return {std::move(peer_io), std::move(session_socket), std::move(peer_socket)};
}

IEC104Proto::LinkConfig MakeConfig(const std::string& name,
                                   IEC104Proto::Role role,
                                   int t0,
                                   int t1,
                                   int t2,
                                   int t3,
                                   uint16_t w) {
  IEC104Proto::LinkConfig config;
  config.set_conn_name(name);
  config.set_role(role);
  config.set_ca(1);
  config.set_oa(1);
  auto* apci = config.mutable_apci();
  apci->set_k(12);
  apci->set_w(w);
  apci->set_t0(t0);
  apci->set_t1(t1);
  apci->set_t2(t2);
  apci->set_t3(t3);
  return config;
}

// 使用真实回环连接观察窗口、确认回调及关闭行为，不直接修改会话内部序号。
struct AckSession {
  boost::asio::io_context io;
  SocketPair sockets = MakeConnectedSockets(io);
  std::shared_ptr<IEC104::CommunicationModeState> modes;
  std::shared_ptr<IEC104::TcpSession> session;
  std::promise<void> closed;
  std::atomic<int> commands{0};
  std::mutex mutex;
  std::vector<uint64_t> acknowledged;
  std::jthread worker;

  explicit AckSession(IEC104Proto::CommunicationMode mode, int t1 = 10,
                      std::shared_ptr<IEC104::CommunicationModeState> sharedModes = {}, int t3 = 15) :
    modes(sharedModes ? std::move(sharedModes) : std::make_shared<IEC104::CommunicationModeState>(mode)) {
    auto config = MakeConfig("确认序号校验", IEC104Proto::ROLE_SERVER, 5, t1, 5, t3, 8);
    config.mutable_apci()->set_k(2);
    config.set_communication_mode(mode);
    session = std::make_shared<IEC104::TcpSession>(io, config, false, nullptr, modes);
    session->SetClosedCallback([this]() { closed.set_value(); });
    session->SetCommandCallback([this](const IEC104::CommandValue&) {
      ++commands;
      return IEC104::CommandResult{};
    });
    session->SetSoeAcknowledgedCallback([this](const std::vector<uint64_t>& sequences) {
      std::lock_guard lock(mutex);
      acknowledged.insert(acknowledged.end(), sequences.begin(), sequences.end());
    });
    session->Start(std::move(sockets.session_socket));
    worker = ModuleManager::StartModuleThread(IEC104LibInfo.LIB_NAME, [this]() { io.run(); });
  }

  ~AckSession() { io.stop(); }

  void Send(const std::vector<uint8_t>& frame) {
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(frame));
  }

  std::vector<uint8_t> Read() {
    return ReadApduWithTimeout(sockets.peer_socket, std::chrono::seconds(2), "确认序号测试");
  }

  void Activate() {
    Send(BuildUFrame(kUStartDtAct));
    ASSERT_EQ(Read(), BuildUFrame(kUStartDtCon));
  }

  // 在对端确认处理完此前发出的报文后，再读取模式及确认回调结果。
  void CheckAlive() {
    Send(BuildUFrame(kUTestFrAct));
    ASSERT_EQ(Read(), BuildUFrame(kUTestFrCon));
  }

  void QueueTelemetry(uint32_t ioa) {
    IEC104::PointValue point{};
    point.ioa = ioa;
    point.type = IEC104Proto::POINT_TYPE_FLOAT;
    point.doubleValue = ioa;
    session->SendPointValue(point, kCotSpontaneous);
  }

  void ExpectTelemetry(uint16_t sendSeq, uint32_t ioa) {
    const auto frame = Read();
    ASSERT_EQ(frame.size(), 20u);
    ASSERT_EQ(FrameTypeOf(frame), FrameType::I);
    EXPECT_EQ(ParseSeq(frame, 2), sendSeq);
    EXPECT_EQ(frame[6], kTypeIdMeasuredValueShort);
    EXPECT_EQ(frame[8], kCotSpontaneous);
    EXPECT_EQ(static_cast<uint32_t>(frame[12]) | (static_cast<uint32_t>(frame[13]) << 8) |
                  (static_cast<uint32_t>(frame[14]) << 16),
              ioa);
  }

  // 逐帧读完再投递下一点，避免同一合包周期内的两个点只占一个窗口位置。
  void FillTelemetryWindow() {
    QueueTelemetry(1);
    ASSERT_NO_FATAL_FAILURE(ExpectTelemetry(0, 1));
    QueueTelemetry(2);
    ASSERT_NO_FATAL_FAILURE(ExpectTelemetry(1, 2));
  }

  void ConfirmT1Probe() {
    ASSERT_EQ(Read(), BuildUFrame(kUTestFrAct));
    Send(BuildUFrame(kUTestFrCon));
  }

  void ExpectT1Counts(bool extended, uint64_t ignoredAfterT1 = 0) {
    const auto status = modes->Snapshot();
    const int t1Reasons = extended ? 2 : 1;
    ASSERT_EQ(status.counts_size(), t1Reasons + (ignoredAfterT1 ? 1 : 0));
    EXPECT_EQ(status.counts(0).reason(), "T1 超时探测");
    EXPECT_EQ(status.counts(0).count(), 1u);
    if (extended) {
      EXPECT_EQ(status.counts(1).reason(), "T1 满窗追加遥测");
      EXPECT_EQ(status.counts(1).count(), 1u);
    }
    if (ignoredAfterT1) {
      EXPECT_EQ(status.counts(t1Reasons).reason(), "S 帧确认号越界");
      EXPECT_EQ(status.counts(t1Reasons).count(), ignoredAfterT1);
    }
  }

  void QueueSoe(uint64_t id) {
    IEC104::SoeEvent event;
    event.eventSequence = id;
    event.value.ioa = 9;
    event.value.type = IEC104Proto::POINT_TYPE_SINGLE;
    event.value.boolValue = id % 2 != 0;
    event.value.tsMs = 1710000000000;
    session->SendSoe(event);
  }

  void ExpectSoe(uint16_t sendSeq) {
    const auto frame = Read();
    ASSERT_GT(frame.size(), 6u);
    EXPECT_EQ(FrameTypeOf(frame), FrameType::I);
    EXPECT_EQ(frame[6], kTypeIdSinglePointWithTime);
    EXPECT_EQ(ParseSeq(frame, 2), sendSeq);
  }

  std::vector<uint64_t> Acknowledged() {
    std::lock_guard lock(mutex);
    return acknowledged;
  }

  void ExpectClosed(const std::vector<uint64_t>& expectedAcknowledged = {},
                    std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    ASSERT_EQ(closed.get_future().wait_for(timeout), std::future_status::ready);
    EXPECT_EQ(commands.load(), 0);
    EXPECT_EQ(Acknowledged(), expectedAcknowledged);
  }

  // 关闭回调本身不能说明线上没有遗漏的探测或越窗发送的数据。
  void ExpectClosedWithoutMoreFrames(std::chrono::milliseconds timeout) {
    ASSERT_NO_FATAL_FAILURE(ExpectClosed({}, timeout));
    ASSERT_TRUE(WaitReadable(sockets.peer_socket, std::chrono::seconds(1)));
    std::array<uint8_t, 1> byte{};
    boost::system::error_code ec;
    EXPECT_EQ(sockets.peer_socket.read_some(boost::asio::buffer(byte), ec), 0u);
    EXPECT_EQ(ec, boost::asio::error::eof);
  }
};
}  // 命名空间结束

// 验证人工转回兼容后继续忽略越界，未恢复时人工切回标准则不能让下一帧再次触发自动切换。
TEST(IEC104TcpSessionTest, RepeatedOutOfRangeAckRespectsManualMode) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
  link.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  const auto first = link.modes->Snapshot();
  ASSERT_TRUE(first.has_active_mode());
  EXPECT_EQ(first.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_TRUE(first.automatic());
  EXPECT_GT(first.last_auto_switch_unix_ms(), 0);
  EXPECT_EQ(first.last_auto_switch_reason(), "S 帧确认号越界");
  ASSERT_EQ(first.counts_size(), 1);
  EXPECT_EQ(first.counts(0).reason(), first.last_auto_switch_reason());
  EXPECT_EQ(first.counts(0).count(), 1u);
  EXPECT_TRUE(link.Acknowledged().empty());

  const auto beforeStandard = link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_EQ(beforeStandard.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_TRUE(beforeStandard.automatic());
  EXPECT_EQ(beforeStandard.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
  EXPECT_EQ(link.modes->Snapshot().active_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_FALSE(link.modes->Snapshot().automatic());
  const auto beforeCompatible = link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  ASSERT_TRUE(beforeCompatible.has_active_mode());
  EXPECT_EQ(beforeCompatible.active_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_FALSE(beforeCompatible.automatic());
  EXPECT_EQ(link.modes->Snapshot().active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_FALSE(link.modes->Snapshot().automatic());
  link.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  const auto manual = link.modes->Snapshot();
  EXPECT_FALSE(manual.automatic());
  EXPECT_EQ(manual.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
  ASSERT_EQ(manual.counts_size(), 1);
  EXPECT_EQ(manual.counts(0).count(), 2u);
  EXPECT_TRUE(link.Acknowledged().empty());

  link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  link.Send(BuildSFrame(8464));
  link.ExpectClosed();
  const auto closed = link.modes->Snapshot();
  EXPECT_FALSE(closed.has_active_mode());
  EXPECT_FALSE(closed.automatic());
  EXPECT_EQ(closed.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
  ASSERT_EQ(closed.counts_size(), 1);
  EXPECT_EQ(closed.counts(0).count(), 2u);
}

// 验证人工与自动兼容均忽略重复越界。只有合法 S/I 确认推进才释放窗口及对应 SOE。
TEST(IEC104TcpSessionTest, CompatibleKeepsWindowUntilCumulativeAckAdvances) {
  const auto exercise = [](IEC104Proto::CommunicationMode mode, bool useIFrame) {
    const bool automatic = mode == IEC104Proto::COMMUNICATION_MODE_STANDARD;
    SCOPED_TRACE(automatic ? "自动切换" : "人工兼容");
    SCOPED_TRACE(useIFrame ? "I 帧确认" : "S 帧确认");
    AckSession link(mode);
    ASSERT_NO_FATAL_FAILURE(link.Activate());
    link.QueueSoe(101);
    link.QueueSoe(102);
    link.QueueSoe(103);
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(1));
    link.Send(BuildSFrame(4917));
    link.Send(BuildSFrame(4917));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    const auto first = link.modes->Snapshot();
    ASSERT_EQ(first.automatic(), automatic);
    ASSERT_EQ(first.counts_size(), 1);
    EXPECT_EQ(first.counts(0).count(), 2u);
    EXPECT_TRUE(link.Acknowledged().empty());

    link.Send(useIFrame ? BuildIFrame(0, 1, {0xFF, 1, 0, 0, 0, 0}) : BuildSFrame(1));
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(2));
    EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
    EXPECT_EQ(link.modes->Snapshot().automatic(), automatic);
    link.Send(BuildSFrame(0));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    const auto second = link.modes->Snapshot();
    EXPECT_EQ(second.automatic(), automatic);
    EXPECT_EQ(second.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
    ASSERT_EQ(second.counts_size(), 1);
    EXPECT_EQ(second.counts(0).count(), 3u);
    EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
    const auto beforeSave = link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    EXPECT_EQ(beforeSave.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    EXPECT_EQ(beforeSave.automatic(), automatic);
    ASSERT_EQ(beforeSave.counts_size(), 1);
    EXPECT_EQ(beforeSave.counts(0).count(), 3u);
    link.Send(BuildSFrame(3));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    EXPECT_EQ(link.Acknowledged(), (std::vector<uint64_t>{101, 102, 103}));
    link.QueueSoe(104);
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(3));
    // 将现场 8471 → 8469 → 8470 平移到基线 3，两个回退确认号都不能释放第 4 条事件。
    link.Send(BuildSFrame(1));
    link.Send(BuildSFrame(2));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    const auto manual = link.modes->Snapshot();
    EXPECT_FALSE(manual.automatic());
    EXPECT_EQ(manual.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
    EXPECT_EQ(manual.last_auto_switch_reason(), first.last_auto_switch_reason());
    ASSERT_EQ(manual.counts_size(), 1);
    EXPECT_EQ(manual.counts(0).count(), 5u);
    EXPECT_EQ(link.Acknowledged(), (std::vector<uint64_t>{101, 102, 103}));
    link.Send(BuildSFrame(4));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    EXPECT_EQ(link.Acknowledged(), (std::vector<uint64_t>{101, 102, 103, 104}));
  };
  for (const bool useIFrame : {false, true}) {
    exercise(IEC104Proto::COMMUNICATION_MODE_STANDARD, useIFrame);
    exercise(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, useIFrame);
  }
}

// 验证重复确认、心跳和重复激活不误确认。新数据发出后，相同的 N(R) 应按当前窗口重新判断。
TEST(IEC104TcpSessionTest, CompatibleRechecksEachAckAgainstOutstandingFrames) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
  link.Send(BuildSFrame(2));
  link.Send(BuildSFrame(0));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  const auto manual = link.modes->Snapshot();
  EXPECT_FALSE(manual.automatic());
  EXPECT_EQ(manual.last_auto_switch_unix_ms(), 0);
  EXPECT_TRUE(manual.last_auto_switch_reason().empty());
  ASSERT_EQ(manual.counts_size(), 1);
  EXPECT_EQ(manual.counts(0).count(), 1u);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.Send(BuildSFrame(2));
  link.Send(BuildSFrame(4917));
  link.Send(BuildSFrame(4917));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_TRUE(link.Acknowledged().empty());
  const auto waiting = link.modes->Snapshot();
  ASSERT_EQ(waiting.counts_size(), 1);
  EXPECT_EQ(waiting.counts(0).count(), 4u);
  link.QueueSoe(102);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(1));
  link.Send(BuildSFrame(2));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_EQ(link.Acknowledged(), (std::vector<uint64_t>{101, 102}));
  const auto recovered = link.modes->Snapshot();
  ASSERT_EQ(recovered.counts_size(), 1);
  EXPECT_EQ(recovered.counts(0).count(), 4u);
}

// 验证两种模式均不会对无待确认数据、异常格式 S 帧及携带非法序号的控制 I 帧进行容错。
TEST(IEC104TcpSessionTest, CompatibleStillRejectsEmptyWindowMalformedAndCommandFrames) {
  const auto reject = [](const std::vector<uint8_t>& frame, bool pending) {
    SCOPED_TRACE(::testing::PrintToString(frame));
    for (const auto mode : {IEC104Proto::COMMUNICATION_MODE_STANDARD, IEC104Proto::COMMUNICATION_MODE_COMPATIBLE}) {
      SCOPED_TRACE(static_cast<int>(mode));
      AckSession link(mode);
      ASSERT_NO_FATAL_FAILURE(link.Activate());
      if (pending) {
        link.QueueSoe(101);
        ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
      }
      link.Send(frame);
      ASSERT_NO_FATAL_FAILURE(link.ExpectClosed());
      const auto status = link.modes->Snapshot();
      EXPECT_EQ(status.counts_size(), 0);
      EXPECT_EQ(status.last_auto_switch_unix_ms(), 0);
    }
  };
  reject(BuildSFrame(2), false);
  reject({0x68, 0x05, 0x01, 0, 4, 0, 0}, true);
  reject({0x68, 0x04, 0x01, 1, 4, 0}, true);
  reject({0x68, 0x04, 0x01, 0, 5, 0}, true);
  reject(BuildIFrame(0, 2, BuildSetpointCommandAsdu(25089, 0.6F, false, kCotActivation)), true);
  reject(BuildIFrame(1, 0, BuildSingleCommandAsdu(1, true, false, kCotActivation)), true);
}

// 验证保留位异常的 S 帧或 I 帧沿用原有确认处理，但不能结束本轮越界或重新触发自动切换。
TEST(IEC104TcpSessionTest, MalformedAckCannotEndOutOfRangeSeries) {
  auto malformedS = BuildSFrame(1);
  malformedS[3] = 1;
  auto malformedI = BuildIFrame(0, 1, {0xFF, 1, 0, 0, 0, 0});
  malformedI[4] |= 1;
  for (const auto &malformed : {malformedS, malformedI}) {
    SCOPED_TRACE(::testing::PrintToString(malformed));
    AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    ASSERT_NO_FATAL_FAILURE(link.Activate());
    link.QueueSoe(101);
    link.QueueSoe(102);
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(1));
    link.Send(BuildSFrame(8463));
    link.Send(malformed);
    link.Send(BuildUFrame(kUTestFrAct));
    ASSERT_EQ(link.Read(), BuildUFrame(kUTestFrCon));
    EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
    link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
    link.Send(BuildSFrame(8463));
    ASSERT_NO_FATAL_FAILURE(link.ExpectClosed({101}));
    const auto closed = link.modes->Snapshot();
    EXPECT_EQ(closed.last_auto_switch_unix_ms(), 0);
    ASSERT_EQ(closed.counts_size(), 1);
    EXPECT_EQ(closed.counts(0).count(), 1u);
  }
}

// 验证 STOPDT 只清理本轮传输记录，保留自动兼容模式，旧 SOE 不会被新确认误认。
TEST(IEC104TcpSessionTest, StopDataTransferClearsAckTolerance) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
  link.Send(BuildSFrame(8463));
  link.Send(BuildUFrame(0x13));
  ASSERT_EQ(link.Read(), BuildUFrame(0x23));
  const auto paused = link.modes->Snapshot();
  ASSERT_TRUE(paused.has_active_mode());
  EXPECT_TRUE(paused.automatic());
  EXPECT_EQ(paused.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  EXPECT_TRUE(link.modes->Snapshot().automatic());
  link.QueueSoe(102);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(1));
  link.Send(BuildSFrame(8463));
  link.Send(BuildSFrame(2));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{102});
  const auto resumed = link.modes->Snapshot();
  EXPECT_EQ(resumed.last_auto_switch_unix_ms(), paused.last_auto_switch_unix_ms());
  ASSERT_EQ(resumed.counts_size(), 1);
  EXPECT_EQ(resumed.counts(0).count(), 2u);
  // 人工切回标准后，已推进的有效确认应允许后续异常再次触发自动切换。
  link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_FALSE(link.modes->Snapshot().automatic());
  link.QueueSoe(103);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(2));
  link.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  const auto switchedAgain = link.modes->Snapshot();
  EXPECT_TRUE(switchedAgain.automatic());
  ASSERT_EQ(switchedAgain.counts_size(), 1);
  EXPECT_EQ(switchedAgain.counts(0).count(), 3u);

  // 这一轮没有有效确认。若 STOPDT 未清除越界记录，重启传输后的首次越界将直接断开。
  link.Send(BuildUFrame(0x13));
  ASSERT_EQ(link.Read(), BuildUFrame(0x23));
  link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(104);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(3));
  link.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_TRUE(link.modes->Snapshot().automatic());
  EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{102});
}

// 验证新 TCP 按当前人工值初始化，旧会话迟到的越界和断开都不能修改新会话的状态或累计值。
TEST(IEC104TcpSessionTest, ReplacedSessionCannotChangeActiveModeOrHistory) {
  AckSession old(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(old.Activate());
  old.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(old.ExpectSoe(0));
  old.Send(BuildSFrame(8463));
  old.Send(BuildSFrame(1));
  old.QueueSoe(102);
  ASSERT_NO_FATAL_FAILURE(old.ExpectSoe(1));
  ASSERT_NO_FATAL_FAILURE(old.CheckAlive());
  const auto first = old.modes->Snapshot();
  ASSERT_TRUE(first.automatic());

  AckSession current(IEC104Proto::COMMUNICATION_MODE_STANDARD, 10, old.modes);
  ASSERT_NO_FATAL_FAILURE(current.Activate());
  old.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(old.ExpectClosed({101}));
  const auto replacement = current.modes->Snapshot();
  EXPECT_TRUE(replacement.has_active_mode());
  EXPECT_EQ(replacement.active_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_FALSE(replacement.automatic());
  EXPECT_EQ(replacement.last_auto_switch_unix_ms(), first.last_auto_switch_unix_ms());
  ASSERT_EQ(replacement.counts_size(), 1);
  EXPECT_EQ(replacement.counts(0).count(), 1u);

  current.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  AckSession next(IEC104Proto::COMMUNICATION_MODE_STANDARD, 10, current.modes);
  ASSERT_NO_FATAL_FAILURE(next.Activate());
  EXPECT_EQ(next.modes->Snapshot().active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_FALSE(next.modes->Snapshot().automatic());
}

// 验证传输层退出时原子保留历史，既有和迟到的 TCP 会话均不能再切换模式或递增计数。
TEST(IEC104TcpSessionTest, RetiredTransportFreezesHistoryAndRejectsLateSessions) {
  AckSession old(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(old.Activate());
  old.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(old.ExpectSoe(0));
  old.Send(BuildSFrame(8463));
  old.Send(BuildSFrame(1));
  ASSERT_NO_FATAL_FAILURE(old.CheckAlive());
  const auto active = old.modes->Snapshot();
  ASSERT_TRUE(active.automatic());
  old.QueueSoe(102);
  ASSERT_NO_FATAL_FAILURE(old.ExpectSoe(1));

  const auto frozen = old.modes->Retire();
  EXPECT_FALSE(frozen.has_active_mode());
  EXPECT_FALSE(frozen.automatic());
  EXPECT_EQ(frozen.last_auto_switch_unix_ms(), active.last_auto_switch_unix_ms());
  EXPECT_EQ(frozen.last_auto_switch_reason(), active.last_auto_switch_reason());
  ASSERT_EQ(frozen.counts_size(), 1);
  EXPECT_EQ(frozen.counts(0).count(), 1u);
  ASSERT_NO_FATAL_FAILURE(old.CheckAlive());
  old.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(old.ExpectClosed({101}));

  // 模拟旧监听器的接入完成通知晚于管理器摘除传输对象。
  AckSession late(IEC104Proto::COMMUNICATION_MODE_STANDARD, 10, old.modes);
  ASSERT_NO_FATAL_FAILURE(late.Activate());
  EXPECT_FALSE(late.modes->Snapshot().has_active_mode());
  const auto before = late.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_FALSE(before.has_active_mode());
  late.QueueSoe(103);
  ASSERT_NO_FATAL_FAILURE(late.ExpectSoe(0));
  late.Send(BuildSFrame(8463));
  ASSERT_NO_FATAL_FAILURE(late.ExpectClosed());
  const auto repeated = late.modes->Retire();
  EXPECT_FALSE(repeated.has_active_mode());
  EXPECT_FALSE(repeated.automatic());
  EXPECT_EQ(repeated.last_auto_switch_unix_ms(), frozen.last_auto_switch_unix_ms());
  EXPECT_EQ(repeated.last_auto_switch_reason(), frozen.last_auto_switch_reason());
  ASSERT_EQ(repeated.counts_size(), 1);
  EXPECT_EQ(repeated.counts(0).count(), 1u);
}

// 验证链路功能重新启动时仅沿用诊断历史，人工配置更新不会为未连接的 TCP 虚构运行模式。
TEST(IEC104TcpSessionTest, RestartUsesOnlyHistoricalModeFields) {
  IEC104Proto::CommunicationModeStatus history;
  history.set_active_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  history.set_automatic(true);
  history.set_last_auto_switch_unix_ms(12345);
  history.set_last_auto_switch_reason("S 帧确认号越界");
  auto* count = history.add_counts();
  count->set_reason(history.last_auto_switch_reason());
  count->set_count(3);
  auto modes = std::make_shared<IEC104::CommunicationModeState>(IEC104Proto::COMMUNICATION_MODE_STANDARD, history);
  const auto before = modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_FALSE(before.has_active_mode());
  EXPECT_FALSE(before.automatic());
  EXPECT_EQ(before.last_auto_switch_unix_ms(), 12345);
  const auto offline = modes->Snapshot();
  EXPECT_FALSE(offline.has_active_mode());
  EXPECT_FALSE(offline.automatic());
  {
    AckSession link(IEC104Proto::COMMUNICATION_MODE_STANDARD, 10, modes);
    ASSERT_NO_FATAL_FAILURE(link.Activate());
    link.QueueSoe(101);
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
    link.Send(BuildSFrame(8463));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    EXPECT_FALSE(modes->Snapshot().automatic());
  }
  const auto ended = modes->Snapshot();
  EXPECT_FALSE(ended.has_active_mode());
  EXPECT_FALSE(ended.automatic());
  EXPECT_EQ(ended.last_auto_switch_unix_ms(), 12345);
  EXPECT_EQ(ended.last_auto_switch_reason(), history.last_auto_switch_reason());
  ASSERT_EQ(ended.counts_size(), 1);
  EXPECT_EQ(ended.counts(0).count(), 4u);
}

// 验证连续越界不重置普通 T1 或中断探测，无测试应答时仍按原期限关闭。
TEST(IEC104TcpSessionTest, IgnoredInvalidAckDoesNotPreventT1Timeout) {
  for (const auto mode : {IEC104Proto::COMMUNICATION_MODE_STANDARD, IEC104Proto::COMMUNICATION_MODE_COMPATIBLE}) {
    SCOPED_TRACE(static_cast<int>(mode));
    AckSession link(mode, 2);
    ASSERT_NO_FATAL_FAILURE(link.Activate());
    link.QueueSoe(101);
    ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
    link.Send(BuildSFrame(8463));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::seconds(1)));
    link.Send(BuildSFrame(8463));
    link.Send(BuildSFrame(8464));
    // 已经等待半个 T1。若越界帧重启了两秒的 T1，此处将等不到探测。
    ASSERT_EQ(ReadApduWithTimeout(link.sockets.peer_socket, std::chrono::milliseconds(1600), "等待原 T1 到期"),
              BuildUFrame(kUTestFrAct));
    const auto probing = link.modes->Snapshot();
    EXPECT_EQ(probing.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    EXPECT_EQ(probing.automatic(), mode == IEC104Proto::COMMUNICATION_MODE_STANDARD);
    ASSERT_EQ(probing.counts_size(), 2);
    EXPECT_EQ(probing.counts(0).reason(), "S 帧确认号越界");
    EXPECT_EQ(probing.counts(0).count(), 3u);
    EXPECT_EQ(probing.counts(1).reason(), "T1 超时探测");
    EXPECT_EQ(probing.counts(1).count(), 1u);
    // 在一秒探测期的中途再发送越界帧，确认仍按原期限关闭。
    ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(500)));
    link.Send(BuildSFrame(8465));
    link.Send(BuildSFrame(8465));
    ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
    ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(800)));
    const auto closed = link.modes->Snapshot();
    EXPECT_FALSE(closed.has_active_mode());
    ASSERT_EQ(closed.counts_size(), 2);
    EXPECT_EQ(closed.counts(0).count(), 5u);
    EXPECT_EQ(closed.counts(1).count(), 1u);
  }
}

// 验证标准模式满窗后仍由首次 T1 直接关闭，不探测、不追加、不自动切换。
TEST(IEC104TcpSessionTest, StandardFullWindowClosesOnT1WithoutProbe) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_STANDARD, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::seconds(2)));
  const auto status = link.modes->Snapshot();
  EXPECT_EQ(status.counts_size(), 0);
  EXPECT_EQ(status.last_auto_switch_unix_ms(), 0);
}

// 验证旧测试应答、重复确认和对方发来的测试请求都不能替代本次探测应答。
TEST(IEC104TcpSessionTest, T1ProbeRequiresMatchingTestConfirmation) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.Send(BuildUFrame(kUTestFrCon));
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_EQ(link.Read(), BuildUFrame(kUTestFrAct));
  auto malformed = BuildUFrame(kUTestFrCon);
  malformed[5] = 1;
  link.Send(malformed);
  link.Send(BuildSFrame(0));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(900)));
  link.ExpectT1Counts(false);
}

// 验证正常窗口和探测等待期均不提前扩窗，第二个窗口的最后一帧完整写出后立即关闭。
TEST(IEC104TcpSessionTest, T1ExtendsTelemetryOnceAndWritesLastFrameBeforeClose) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(500)));
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(200)));
  ASSERT_NO_FATAL_FAILURE(link.ExpectT1Counts(false));
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(2, 3));
  ASSERT_NO_FATAL_FAILURE(link.ExpectT1Counts(true));
  link.QueueTelemetry(4);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(3, 4));
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(700)));
  link.ExpectT1Counts(true);
}

// 验证扩窗和排空时的连续越界不释放额度，部分确认后降到 K 以下才补发，后续事件按真实序号确认。
TEST(IEC104TcpSessionTest, PartialAckAfterT1ExtensionRestoresOrdinaryWindow) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  link.QueueTelemetry(4);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(2, 3));
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(100)));
  link.Send(BuildSFrame(4));
  link.Send(BuildSFrame(4));
  link.Send(BuildSFrame(1));
  // 仍有两帧未确认，回退的 N(R) 不能让第 4 个点提前发出。
  link.Send(BuildSFrame(0));
  link.Send(BuildSFrame(0));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(150)));
  link.Send(BuildIFrame(0, 2, {0xFF, 1, 0, 0, 0, 0}));
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(3, 4));
  link.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  link.Send(BuildSFrame(3));
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(4));
  link.Send(BuildSFrame(4));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_TRUE(link.Acknowledged().empty());
  link.Send(BuildSFrame(5));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
  link.ExpectT1Counts(true, 4);
}

// 验证优先队列中的总召确认不能使用额外窗口，也不允许已排队的遥测抢先发送。
TEST(IEC104TcpSessionTest, T1ExtensionPreservesControlPriority) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  link.Send(BuildIFrame(0, 0, BuildInterrogationAsdu(kCotActivation, kQoiStation)));
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(700)));
  ASSERT_NO_FATAL_FAILURE(link.ExpectT1Counts(true));
  link.Send(BuildSFrame(2));
  const auto confirmation = link.Read();
  ASSERT_GT(confirmation.size(), 8u);
  EXPECT_EQ(ParseSeq(confirmation, 2), 2u);
  EXPECT_EQ(confirmation[6], kTypeIdInterrogationCmd);
  EXPECT_EQ(confirmation[8], kCotActivationCon);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(3, 3));
}

// 验证快照与普通遥测即使类型及传送原因相同，也不能混在首批中获得追加额度。
TEST(IEC104TcpSessionTest, T1RejectsSpontaneousFloatSnapshotInOriginalWindow) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueTelemetry(1);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(0, 1));
  IEC104::PointValue point{};
  point.ioa = 2;
  point.type = IEC104Proto::POINT_TYPE_FLOAT;
  ASSERT_TRUE(link.session->SendPointValuesWithoutTime({point}, kCotSpontaneous, true));
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(1, 2));
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(900)));
  link.ExpectT1Counts(false);
}

// 验证额外窗口不能越过队首事件取后方遥测，收到迟到确认后按原顺序发送。
TEST(IEC104TcpSessionTest, T1ExtensionCannotBypassQueuedSoe) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueSoe(101);
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(700)));
  ASSERT_NO_FATAL_FAILURE(link.ExpectT1Counts(true));
  EXPECT_TRUE(link.Acknowledged().empty());
  link.Send(BuildSFrame(1));
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(2));
  link.Send(BuildSFrame(3));
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(3, 3));
  EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
}

// 验证首批包含未确认事件时，即使测试应答正常也不能扩窗或误报事件已确认。
TEST(IEC104TcpSessionTest, T1MixedWindowCannotExtendAfterTestConfirmation) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(101);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
  link.QueueTelemetry(2);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(1, 2));
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(900)));
  link.ExpectT1Counts(false);
}

// 验证额外窗口只发送真实待发数据，迟到遥测、连续越界和心跳都不能顺延最终期限。
TEST(IEC104TcpSessionTest, LateTelemetryAndHeartbeatDoNotExtendT1Deadline) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  // 探测等待半秒、额外窗口一秒，在额外窗口中段才投递第一帧。
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(1000)));
  ASSERT_NO_FATAL_FAILURE(link.ExpectT1Counts(true));
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(2, 3));
  link.Send(BuildSFrame(4917));
  link.Send(BuildSFrame(4917));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(800)));
  link.ExpectT1Counts(true, 2);
}

// 验证探测应答已处理后，连续切回标准再转兼容也不能沿用这次探测的扩窗资格。
TEST(IEC104TcpSessionTest, SwitchingModesInvalidatesConfirmedT1Probe) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ConfirmT1Probe());
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  const auto beforeStandard = link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_EQ(beforeStandard.active_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  const auto beforeCompatible = link.modes->ApplyConfiguredMode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_EQ(beforeCompatible.active_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(900)));
  link.ExpectT1Counts(false);
}

// 验证探测期间连续越界后，迟到的累计确认直接恢复传输，无需等待测试应答或探测截止时间。
TEST(IEC104TcpSessionTest, LateAckDuringT1ProbeResumesSoeWithoutTestConfirmation) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.QueueSoe(101);
  link.QueueSoe(102);
  link.QueueSoe(103);
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(0));
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(1));
  ASSERT_EQ(link.Read(), BuildUFrame(kUTestFrAct));
  link.Send(BuildSFrame(4917));
  link.Send(BuildSFrame(4917));
  link.Send(BuildSFrame(1));
  ASSERT_NO_FATAL_FAILURE(link.ExpectSoe(2));
  EXPECT_EQ(link.Acknowledged(), std::vector<uint64_t>{101});
  link.Send(BuildSFrame(3));
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(700)));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  EXPECT_EQ(link.Acknowledged(), (std::vector<uint64_t>{101, 102, 103}));
  link.ExpectT1Counts(false, 2);
}

// 验证停止传输后旧探测和旧 T1 不会扩窗或关闭新一轮，原有测试确认仍可正常应答。
TEST(IEC104TcpSessionTest, StopDtInvalidatesT1ProbeAndItsTimer) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  ASSERT_EQ(link.Read(), BuildUFrame(kUTestFrAct));
  link.Send(BuildUFrame(0x13));
  ASSERT_EQ(link.Read(), BuildUFrame(0x23));
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  link.Send(BuildUFrame(kUTestFrCon));
  link.QueueTelemetry(3);
  ASSERT_NO_FATAL_FAILURE(link.ExpectTelemetry(2, 3));
  ASSERT_FALSE(WaitReadable(link.sockets.peer_socket, std::chrono::milliseconds(650)));
  link.Send(BuildSFrame(3));
  ASSERT_NO_FATAL_FAILURE(link.CheckAlive());
  link.ExpectT1Counts(false);
}

// 验证标准模式停止并恢复传输不会延期原有心跳，也不会在原请求仍待确认时重发。
TEST(IEC104TcpSessionTest, StopDtDoesNotRenewPendingStandardHeartbeat) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_STANDARD, 10, {}, 1);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_EQ(link.Read(), BuildUFrame(kUTestFrAct));
  link.Send(BuildUFrame(0x13));
  ASSERT_EQ(link.Read(), BuildUFrame(0x23));
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(1600)));
  EXPECT_EQ(link.modes->Snapshot().counts_size(), 0);
}

// 验证第 2 秒的 T3 请求在第 3 秒被 T1 复用，第 4 秒仍按原测试期限关闭且不重复发请求。
TEST(IEC104TcpSessionTest, T1ReusesOutstandingT3ProbeAndOriginalDeadline) {
  AckSession link(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE, 3, {}, 2);
  ASSERT_NO_FATAL_FAILURE(link.Activate());
  ASSERT_NO_FATAL_FAILURE(link.FillTelemetryWindow());
  link.QueueTelemetry(3);
  ASSERT_EQ(ReadApduWithTimeout(link.sockets.peer_socket, std::chrono::seconds(3), "等待空闲测试请求"),
            BuildUFrame(kUTestFrAct));
  EXPECT_EQ(link.modes->Snapshot().counts_size(), 0);
  ASSERT_NO_FATAL_FAILURE(link.ExpectClosedWithoutMoreFrames(std::chrono::milliseconds(2350)));
  link.ExpectT1Counts(false);
}

// 验证 TCP 会话建立和停止时都会回调独立的连接状态。
TEST(IEC104TcpSessionTest, ConnectionStateCallbackTracksStartAndStop) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("connection-state", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);

  std::promise<IEC104Proto::ConnectionState> connectedPromise;
  std::promise<IEC104Proto::ConnectionState> disconnectedPromise;
  std::atomic<bool> connectedDelivered{false};
  std::atomic<bool> disconnectedDelivered{false};
  session->SetConnectionStateCallback([&](IEC104Proto::ConnectionState state) {
    if (state == IEC104Proto::CONNECTION_STATE_CONNECTED &&
        !connectedDelivered.exchange(true)) {
      connectedPromise.set_value(state);
    } else if (state == IEC104Proto::CONNECTION_STATE_DISCONNECTED &&
               !disconnectedDelivered.exchange(true)) {
      disconnectedPromise.set_value(state);
    }
  });
  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME, [&]() { io->run(); });

  auto connected = connectedPromise.get_future();
  ASSERT_EQ(connected.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);
  EXPECT_EQ(connected.get(), IEC104Proto::CONNECTION_STATE_CONNECTED);

  session->Stop();
  auto disconnected = disconnectedPromise.get_future();
  ASSERT_EQ(disconnected.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);
  EXPECT_EQ(disconnected.get(), IEC104Proto::CONNECTION_STATE_DISCONNECTED);
  io->stop();
}

// 验证会话采集完整收发 APDU，断开后仍能通过原订阅接收重建会话的报文。
TEST(IEC104TcpSessionTest, CapturesApduAndPersistsSubscriptionAcrossSessions) {
  auto all = std::make_shared<IEC104::FrameCapture>(std::chrono::seconds(12));
  auto allSubscription = all->Subscribe();
  auto capture = std::make_shared<IEC104::FrameCapture>(all, 42, "frame-monitor");
  auto subscription = capture->Subscribe();
  auto anotherCapture = std::make_shared<IEC104::FrameCapture>();
  auto otherSubscription = anotherCapture->Subscribe();
  anotherCapture->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 2>{0x68, 0x00});

  for (int attempt = 0; attempt < 2; ++attempt) {
    auto io = std::make_shared<boost::asio::io_context>();
    auto sockets = MakeConnectedSockets(*io);
    auto config = MakeConfig("frame-monitor", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
    auto session = std::make_shared<IEC104::TcpSession>(*io, config, false, capture);
    session->Start(std::move(sockets.session_socket));

    const auto request = BuildUFrame(kUStartDtAct);
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));
    io->run_for(std::chrono::milliseconds(100));
    const auto response = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(1000), "STARTDT_CON");
    ASSERT_EQ(response, BuildUFrame(kUStartDtCon));
    session->Stop();
    io->run();

    const auto stopWaiting = [] { return true; };
    auto rx = subscription->Read(stopWaiting);
    ASSERT_TRUE(rx);
    EXPECT_EQ(rx->kind(), IEC104Proto::FRAME_EVENT_KIND_RX);
    EXPECT_EQ(rx->apdu(), std::string(request.begin(), request.end()));
    EXPECT_GT(rx->timestamp_ms(), 0);
    auto tx = subscription->Read(stopWaiting);
    ASSERT_TRUE(tx);
    EXPECT_EQ(tx->kind(), IEC104Proto::FRAME_EVENT_KIND_TX);
    EXPECT_EQ(tx->apdu(), std::string(response.begin(), response.end()));
    auto disconnected = subscription->Read(stopWaiting);
    ASSERT_TRUE(disconnected);
    EXPECT_EQ(disconnected->kind(), IEC104Proto::FRAME_EVENT_KIND_DISCONNECTED);
    EXPECT_FALSE(subscription->Read(stopWaiting));
    for (const auto* original : {&*rx, &*tx, &*disconnected}) {
      auto aggregate = allSubscription->Read(stopWaiting);
      ASSERT_TRUE(aggregate);
      EXPECT_EQ(aggregate->conn_id(), 42u);
      EXPECT_EQ(aggregate->conn_name(), "frame-monitor");
      EXPECT_EQ(aggregate->kind(), original->kind());
      EXPECT_EQ(aggregate->apdu(), original->apdu());
    }
    EXPECT_FALSE(allSubscription->Read(stopWaiting));
  }

  auto otherRx = otherSubscription->Read([] { return true; });
  ASSERT_TRUE(otherRx);
  EXPECT_EQ(otherRx->apdu(), (std::string{static_cast<char>(0x68), 0x00}));
  EXPECT_FALSE(otherSubscription->Read([] { return true; }));
}

// 验证套接字写入失败产生独立的错误和断开事件，且不会生成发送成功事件。
TEST(IEC104TcpSessionTest, FrameCaptureReportsWriteFailureSeparatelyFromDisconnect) {
  boost::asio::io_context io;
  auto sockets = MakeConnectedSockets(io);
  auto capture = std::make_shared<IEC104::FrameCapture>();
  auto subscription = capture->Subscribe();
  auto config = MakeConfig("failed-write-monitor", IEC104Proto::ROLE_CLIENT, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(io, config, true, capture);
  sockets.session_socket.shutdown(tcp::socket::shutdown_send);
  session->Start(std::move(sockets.session_socket));
  io.run_for(std::chrono::milliseconds(500));

  const auto stopWaiting = [] { return true; };
  auto failedWrite = subscription->Read(stopWaiting);
  ASSERT_TRUE(failedWrite);
  EXPECT_EQ(failedWrite->kind(), IEC104Proto::FRAME_EVENT_KIND_WRITE_ERROR);
  EXPECT_FALSE(failedWrite->detail().empty());
  EXPECT_TRUE(failedWrite->apdu().empty());
  auto disconnected = subscription->Read(stopWaiting);
  ASSERT_TRUE(disconnected);
  EXPECT_EQ(disconnected->kind(), IEC104Proto::FRAME_EVENT_KIND_DISCONNECTED);
  EXPECT_FALSE(subscription->Read(stopWaiting));
}

// 验证慢订阅只保留有界数量的最近记录，丢帧数按次报告且不会影响已跟上的订阅。
TEST(IEC104TcpSessionTest, FrameCaptureReportsOnlyOverwrittenFramesForSlowReader) {
  auto capture = std::make_shared<IEC104::FrameCapture>();
  auto slow = capture->Subscribe();
  auto fast = capture->Subscribe();
  const auto stopWaiting = [] { return true; };

  for (size_t index = 0; index < IEC104::FrameCapture::kQueueCapacity + 3; ++index) {
    capture->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 1>{static_cast<uint8_t>(index)});
    auto event = fast->Read(stopWaiting);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->kind(), IEC104Proto::FRAME_EVENT_KIND_RX);
  }
  auto dropped = slow->Read(stopWaiting);
  ASSERT_TRUE(dropped);
  EXPECT_EQ(dropped->kind(), IEC104Proto::FRAME_EVENT_KIND_DROPPED);
  EXPECT_EQ(dropped->dropped_count(), 3u);
  auto oldest = slow->Read(stopWaiting);
  ASSERT_TRUE(oldest);
  EXPECT_EQ(oldest->kind(), IEC104Proto::FRAME_EVENT_KIND_RX);
  EXPECT_EQ(oldest->apdu(), std::string(1, '\x03'));

  for (size_t index = 1; index < IEC104::FrameCapture::kQueueCapacity; ++index) {
    auto event = slow->Read(stopWaiting);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->kind(), IEC104Proto::FRAME_EVENT_KIND_RX);
  }
  EXPECT_FALSE(slow->Read(stopWaiting));
  EXPECT_FALSE(fast->Read(stopWaiting));
}

// 验证切换旧单连接订阅时，只在最后一个读者退出后释放缓冲，不影响全连接流。
TEST(IEC104TcpSessionTest, SingleLinkCaptureReleasesStorageOnLastReader) {
  using Peer = IEC104::FrameCaptureTestPeer;
  auto all = std::make_shared<IEC104::FrameCapture>(IEC104::FrameCapture::kResumeWindow);
  auto aggregate = all->Subscribe();
  auto capture = std::make_shared<IEC104::FrameCapture>(all, 5, "single");
  EXPECT_FALSE(Peer::Allocated(*capture));
  for (uint8_t i : {1, 2}) {
    auto first = capture->Subscribe();
    auto second = capture->Subscribe();
    ASSERT_TRUE(Peer::Allocated(*capture));
    first.reset();
    EXPECT_TRUE(Peer::Allocated(*capture));
    EXPECT_FALSE(second->Read([] { return true; }));
    capture->Publish(IEC104Proto::FRAME_EVENT_KIND_TX, std::array<uint8_t, 1>{i});
    ASSERT_TRUE(second->Read([] { return true; }));
    second.reset();
    EXPECT_FALSE(Peer::Allocated(*capture));
    auto event = aggregate->Read([] { return true; });
    ASSERT_TRUE(event);
    EXPECT_EQ(event->apdu(), std::string(1, static_cast<char>(i)));
    EXPECT_EQ(event->sequence(), i);
  }
}

// 验证晚提交的写者不会导致提前报缺口，跨环回后也不会覆盖新记录。
TEST(IEC104TcpSessionTest, FrameCaptureWaitsForPendingTicketsAndIgnoresLateWrites) {
  using Peer = IEC104::FrameCaptureTestPeer;
  auto capture = std::make_shared<IEC104::FrameCapture>();
  auto sub = capture->Subscribe();
  const auto stop = [] { return true; };
  const auto first = Peer::Reserve(*capture);
  Peer::Commit(*capture, Peer::Reserve(*capture), 2);
  EXPECT_FALSE(sub->Read(stop));
  Peer::Commit(*capture, first, 1);
  for (char expected : {1, 2}) {
    auto event = sub->Read(stop);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->apdu(), std::string(1, expected));
  }
  const auto stale = Peer::Reserve(*capture);
  for (size_t i = 0; i < IEC104::FrameCapture::kQueueCapacity; ++i) {
    Peer::Commit(*capture, Peer::Reserve(*capture), 3);
  }
  Peer::Commit(*capture, stale, 4);
  auto gap = sub->Read(stop);
  ASSERT_TRUE(gap);
  EXPECT_EQ(gap->dropped_count(), 1u);
  for (size_t i = 0; i < IEC104::FrameCapture::kQueueCapacity; ++i) {
    auto event = sub->Read(stop);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->apdu(), std::string(1, char(3)));
  }
}

// 验证全量订阅短时断开保留记录，超出容量按全局序号精确报告，首次订阅跳过旧数据。
TEST(IEC104TcpSessionTest, AllFramesResumesAfterGapAndNewReadersStartAtHighWater) {
  auto all = std::make_shared<IEC104::FrameCapture>(std::chrono::seconds(12));
  auto link = std::make_shared<IEC104::FrameCapture>(all, 7, "link");
  EXPECT_FALSE(link->HasSubscribers());
  auto sub = all->Subscribe();
  auto ready = sub->Ready();
  ASSERT_FALSE(ready.capture_id().empty());
  sub.reset();
  EXPECT_TRUE(link->HasSubscribers());
  const std::array<uint8_t, 257> fullApdu{0x68, 0xff};
  for (size_t i = 0; i < IEC104::FrameCapture::kAllQueueCapacity + 3; ++i) {
    link->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, fullApdu);
  }
  auto resumed = all->Subscribe(ready.capture_id(), ready.sequence());
  ASSERT_TRUE(resumed);
  EXPECT_EQ(resumed->Ready().sequence(), ready.sequence());
  auto gap = resumed->Read([] { return true; });
  ASSERT_TRUE(gap);
  EXPECT_EQ(gap->kind(), IEC104Proto::FRAME_EVENT_KIND_DROPPED);
  EXPECT_EQ(gap->dropped_count(), 3u);
  EXPECT_EQ(gap->sequence(), ready.sequence() + 3);
  EXPECT_TRUE(gap->conn_name().empty());
  EXPECT_EQ(gap->conn_id(), 0u);
  auto frame = resumed->Read([] { return true; });
  ASSERT_TRUE(frame);
  EXPECT_EQ(frame->sequence(), gap->sequence() + 1);
  EXPECT_EQ(frame->conn_id(), 7u);
  EXPECT_EQ(frame->apdu(), std::string(fullApdu.begin(), fullApdu.end()));
  for (const auto& id : {std::string(), std::string("expired")}) {
    auto fresh = all->Subscribe(id, 0);
    ASSERT_TRUE(fresh);
    EXPECT_EQ(fresh->Ready().capture_id(), ready.capture_id());
    EXPECT_EQ(fresh->Ready().sequence(), ready.sequence() + IEC104::FrameCapture::kAllQueueCapacity + 3);
    EXPECT_FALSE(fresh->Read([] { return true; }));
  }
}

// 验证并发链路写满一圈后每条记录仍完整，按采集序号只出现一次。
TEST(IEC104TcpSessionTest, ConcurrentFramePublishersPreservePerLinkOrderAndBytes) {
  auto all = std::make_shared<IEC104::FrameCapture>(std::chrono::seconds(12));
  auto sub = all->Subscribe();
  const auto startSequence = sub->Ready().sequence();
  constexpr size_t kWriters = 4;
  constexpr size_t kCount = IEC104::FrameCapture::kAllQueueCapacity / kWriters;
  std::array<std::jthread, kWriters> writers;
  for (size_t i = 0; i < writers.size(); ++i) {
    writers[i] = ModuleManager::StartModuleThread(IEC104LibInfo.LIB_NAME, [all, i] {
      auto link = std::make_shared<IEC104::FrameCapture>(all, i + 1, std::to_string(i));
      for (size_t j = 0; j < kCount; ++j) {
        link->Publish(IEC104Proto::FRAME_EVENT_KIND_TX,
                      std::array<uint8_t, 3>{static_cast<uint8_t>(i), static_cast<uint8_t>(j >> 8), static_cast<uint8_t>(j)});
      }
    });
  }
  std::array<size_t, kWriters> seen{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (size_t n = 0; n < kCount * kWriters; ++n) {
    auto event = sub->Read([&] { return std::chrono::steady_clock::now() >= deadline; });
    ASSERT_TRUE(event);
    ASSERT_EQ(event->kind(), IEC104Proto::FRAME_EVENT_KIND_TX);
    EXPECT_EQ(event->sequence(), startSequence + n + 1);
    const auto i = event->conn_id() - 1;
    ASSERT_LT(i, kWriters);
    const size_t j = seen[i]++;
    EXPECT_EQ(event->conn_name(), std::to_string(i));
    EXPECT_EQ(event->apdu(), (std::string{static_cast<char>(i), static_cast<char>(j >> 8), static_cast<char>(j)}));
  }
  for (const auto count : seen) EXPECT_EQ(count, kCount);
}

// 验证续传期结束后停止采集，旧实例游标不能读取上一次采集的记录。
TEST(IEC104TcpSessionTest, ExpiredCaptureRestartsWithANewIdentity) {
  auto all = std::make_shared<IEC104::FrameCapture>(std::chrono::milliseconds::zero());
  auto sub = all->Subscribe();
  auto ready = sub->Ready();
  all->Publish(IEC104Proto::FRAME_EVENT_KIND_DISCONNECTED);
  sub.reset();
  EXPECT_FALSE(all->HasSubscribers());
  all->Publish(IEC104Proto::FRAME_EVENT_KIND_DISCONNECTED);
  auto next = all->Subscribe(ready.capture_id(), ready.sequence());
  ASSERT_TRUE(next);
  EXPECT_NE(next->Ready().capture_id(), ready.capture_id());
  EXPECT_EQ(next->Ready().sequence(), ready.sequence() + 1);
  EXPECT_FALSE(all->Subscribe(next->Ready().capture_id(), ready.sequence()));
  EXPECT_FALSE(next->Read([] { return true; }));
}

// 验证写者占用整圈前的同一槽位时，末帧的入口缺口会独立报告且不会重复。
TEST(IEC104TcpSessionTest, BusySlotReportsLastMissEvenWhenPreviousWriterResumesLate) {
  using Peer = IEC104::FrameCaptureTestPeer;
  auto all = std::make_shared<IEC104::FrameCapture>(IEC104::FrameCapture::kResumeWindow);
  auto slow = all->Subscribe();
  const auto paused = Peer::Reserve(*all);
  auto& writing = Peer::Writing(*all, paused);
  ASSERT_FALSE(writing.test_and_set());
  for (size_t i = 1; i < IEC104::FrameCapture::kAllQueueCapacity; ++i) {
    all->Publish(IEC104Proto::FRAME_EVENT_KIND_DISCONNECTED);
  }
  auto fresh = all->Subscribe();
  const auto cursor = fresh->Ready().sequence();
  all->Publish(IEC104Proto::FRAME_EVENT_KIND_TX, std::array<uint8_t, 1>{1});
  writing.clear();
  Peer::Commit(*all, paused, 2);
  auto lost = fresh->Read([] { return true; });
  ASSERT_TRUE(lost);
  EXPECT_EQ(lost->kind(), IEC104Proto::FRAME_EVENT_KIND_DROPPED);
  EXPECT_EQ(lost->dropped_count(), 1u);
  EXPECT_EQ(lost->sequence(), cursor + 1);
  EXPECT_EQ(lost->detail(), "监看采集入口溢出");
  EXPECT_FALSE(fresh->Read([] { return true; }));
  auto overwritten = slow->Read([] { return true; });
  ASSERT_TRUE(overwritten);
  EXPECT_EQ(overwritten->sequence(), paused);
  EXPECT_EQ(overwritten->detail(), "监看缓冲已覆盖");
}

// 验证入口无法存入的末条记录独立报告，不依赖后续正常流量才能发现缺口。
TEST(IEC104TcpSessionTest, AllFramesReportsFinalRejectedRecordWithoutFurtherTraffic) {
  auto all = std::make_shared<IEC104::FrameCapture>(IEC104::FrameCapture::kResumeWindow);
  auto sub = all->Subscribe();
  const auto first = sub->Ready().sequence();
  all->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 258>{});
  auto gap = sub->Read([] { return true; });
  ASSERT_TRUE(gap);
  EXPECT_EQ(gap->kind(), IEC104Proto::FRAME_EVENT_KIND_DROPPED);
  EXPECT_EQ(gap->dropped_count(), 1u);
  EXPECT_EQ(gap->sequence(), first + 1);
  EXPECT_FALSE(gap->detail().empty());
  EXPECT_FALSE(sub->Read([] { return true; }));
}

// 验证 t3 发送 TESTFR_ACT 后，未收到 TESTFR_CON 会在下一次 t3 超时时关闭会话并回调断开状态。
TEST(IEC104TcpSessionTest, T3TestFrameConfirmationTimeoutClosesSession) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("t3-test-confirm-timeout", IEC104Proto::ROLE_SERVER, 5, 5, 1, 1, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);

  std::promise<void> disconnectedPromise;
  session->SetConnectionStateCallback([&](IEC104Proto::ConnectionState state) {
    if (state == IEC104Proto::CONNECTION_STATE_DISCONNECTED) {
      try {
        disconnectedPromise.set_value();
      } catch (const std::future_error&) {
      }
    }
  });
  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME, [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  auto startCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON");
  ASSERT_FALSE(startCon.empty());
  ASSERT_EQ(startCon[2], kUStartDtCon);

  auto testAct = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2500), "TESTFR_ACT");
  ASSERT_FALSE(testAct.empty());
  EXPECT_EQ(testAct[2], kUTestFrAct);

  auto disconnected = disconnectedPromise.get_future();
  ASSERT_EQ(disconnected.wait_for(std::chrono::milliseconds(2500)), std::future_status::ready);
  EXPECT_TRUE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(100)));
  boost::system::error_code ec;
  sockets.peer_socket.close(ec);
  io->stop();
}

// 验证：从站激活后无需总召或真实数据更新即可发送初始快照，重复 STARTDT 不重复发送。
TEST(IEC104TcpSessionTest, SlaveSendsActivationSnapshotWithoutInterrogation) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("fixed-activation", IEC104Proto::ROLE_SERVER, 5, 5, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetActivationSnapshotProvider([] {
    IEC104::PointValue value;
    value.ioa = 0x4001;
    value.type = IEC104Proto::POINT_TYPE_FLOAT;
    value.doubleValue = 10;
    value.tsMs = 1234;
    return std::vector<IEC104::PointValue>{value};
  });
  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME, [&]() { io->run(); });
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "激活确认").empty());
  const auto frame = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "固定值自发报文");
  ASSERT_GE(frame.size(), 20);
  EXPECT_EQ(frame[6], kTypeIdMeasuredValueShort);
  EXPECT_EQ(frame[8], kCotSpontaneous);
  float received = 0;
  std::memcpy(&received, frame.data() + 15, sizeof(received));
  EXPECT_EQ(received, 10);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "再次激活确认").empty());
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(100)));
  session->Stop();
  io->stop();
}

// 验证：客户端在收到 STARTDT 确认后会自动发送总召。
TEST(IEC104TcpSessionTest, ClientAutoInterrogationAfterStartDt) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("auto-interrogation", IEC104Proto::ROLE_CLIENT, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, true);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_ACT");
  ASSERT_FALSE(start_act.empty());
  EXPECT_EQ(FrameTypeOf(start_act), FrameType::U);
  EXPECT_EQ(start_act[2], kUStartDtAct);

  auto start_con = BuildUFrame(kUStartDtCon);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_con));

  auto interrogation = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "INTERROGATION");
  ASSERT_FALSE(interrogation.empty());
  ASSERT_EQ(FrameTypeOf(interrogation), FrameType::I);
  ASSERT_GT(interrogation.size(), 6u);
  EXPECT_EQ(interrogation[6], kTypeIdInterrogationCmd);
  EXPECT_EQ(static_cast<uint8_t>(interrogation[8] & 0x3F), kCotActivation);
  EXPECT_EQ(interrogation.back(), kQoiStation);

  session->Stop();
  io->stop();
}

// 验证总召快照包含混合点类型时，会按类型分别编码为单点和短浮点报文。
TEST(IEC104TcpSessionTest, InterrogationSnapshotWithMixedPointTypes) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("interrogation-mixed-types", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.set_point_with_time(false);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);

  session->SetInterrogationSnapshotProvider([] {
    IEC104::PointValue single;
    single.ioa = 200;
    single.type = IEC104Proto::POINT_TYPE_SINGLE;
    single.boolValue = true;

    IEC104::PointValue measured;
    measured.ioa = 100;
    measured.type = IEC104Proto::POINT_TYPE_FLOAT;
    measured.doubleValue = 12.5;

    // 首个点故意使用单点，覆盖按首点类型编码整批快照的回归场景。
    return std::vector<IEC104::PointValue>{single, measured};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "总召启动确认");
  ASSERT_FALSE(start_con.empty());
  ASSERT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto interrogation = BuildIFrame(0, 0, BuildInterrogationAsdu(kCotActivation, kQoiStation));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(interrogation));

  bool foundConfirmation = false;
  bool foundSingle = false;
  bool foundMeasured = false;
  bool foundTermination = false;
  for (int i = 0; i < 4; ++i) {
    auto apdu = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "总召响应");
    ASSERT_FALSE(apdu.empty());
    ASSERT_EQ(FrameTypeOf(apdu), FrameType::I);
    ASSERT_GT(apdu.size(), 7u);

    const auto typeId = apdu[6];
    const auto cause = static_cast<uint8_t>(apdu[8] & 0x3F);
    const auto count = static_cast<uint8_t>(apdu[7] & 0x7F);
    if (typeId == kTypeIdInterrogationCmd && cause == kCotActivationCon) {
      EXPECT_EQ(count, 1);
      EXPECT_EQ(apdu.back(), kQoiStation);
      foundConfirmation = true;
    } else if (typeId == kTypeIdSinglePoint) {
      foundSingle = true;
      EXPECT_EQ(cause, kCotInterrogatedByStation);
      EXPECT_EQ(count, 1);
      ASSERT_GE(apdu.size(), 16u);
      EXPECT_EQ(static_cast<uint32_t>(apdu[12]) |
                    (static_cast<uint32_t>(apdu[13]) << 8) |
                    (static_cast<uint32_t>(apdu[14]) << 16),
                200u);
      EXPECT_EQ(apdu[15] & 0x01, 0x01);
    } else if (typeId == kTypeIdMeasuredValueShort) {
      foundMeasured = true;
      EXPECT_EQ(cause, kCotInterrogatedByStation);
      EXPECT_EQ(count, 1);
      ASSERT_GE(apdu.size(), 20u);
      EXPECT_EQ(static_cast<uint32_t>(apdu[12]) |
                    (static_cast<uint32_t>(apdu[13]) << 8) |
                    (static_cast<uint32_t>(apdu[14]) << 16),
                100u);
      uint32_t bits = static_cast<uint32_t>(apdu[15]) |
          (static_cast<uint32_t>(apdu[16]) << 8) |
          (static_cast<uint32_t>(apdu[17]) << 16) |
          (static_cast<uint32_t>(apdu[18]) << 24);
      float value = 0.0F;
      std::memcpy(&value, &bits, sizeof(value));
      EXPECT_FLOAT_EQ(value, 12.5F);
      EXPECT_EQ(apdu[19], 0x00);
    } else if (typeId == kTypeIdInterrogationCmd) {
      EXPECT_EQ(cause, kCotActivationTermination);
      EXPECT_EQ(apdu.back(), kQoiStation);
      foundTermination = true;
    } else {
      ADD_FAILURE() << "总召响应出现未预期类型: " << static_cast<int>(typeId);
    }
  }

  EXPECT_TRUE(foundConfirmation);
  EXPECT_TRUE(foundSingle);
  EXPECT_TRUE(foundMeasured);
  EXPECT_TRUE(foundTermination);

  session->Stop();
  io->stop();
}

// 验证总召连续无时标遥信按 VSQ 和 ASDU 字节数拆帧，保留每个 IOA 的值和品质。
TEST(IEC104TcpSessionTest, InterrogationSplitsSinglePointsAtVsqAndAsduLimits) {
  struct Scenario {
    uint32_t pointCount;
    uint32_t maxAsduBytes;
    std::vector<size_t> framePointCounts;
  };
  const Scenario scenarios[] = {
      {127, 249, {127}},
      {128, 249, {127, 1}},
      {168, 249, {127, 41}},
      {168, 100, {91, 77}},
  };

  for (const auto &scenario : scenarios) {
    SCOPED_TRACE(::testing::Message() << "总召点数=" << scenario.pointCount
                                      << "，ASDU 字节上限=" << scenario.maxAsduBytes);
    auto io = std::make_shared<boost::asio::io_context>();
    auto sockets = MakeConnectedSockets(*io);
    auto config = MakeConfig("interrogation-vsq-limit", IEC104Proto::ROLE_SERVER, 5, 5, 1, 5, 8);
    config.set_point_with_time(false);
    config.set_point_use_standard_limit(scenario.maxAsduBytes == 249);
    config.set_point_max_asdu_bytes(scenario.maxAsduBytes);
    auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
    session->SetInterrogationSnapshotProvider([pointCount = scenario.pointCount] {
      std::vector<IEC104::PointValue> points;
      points.reserve(pointCount);
      for (uint32_t ioa = 1; ioa <= pointCount; ++ioa) {
        IEC104::PointValue point{};
        point.ioa = ioa;
        point.type = IEC104Proto::POINT_TYPE_SINGLE;
        point.boolValue = ioa % 2 != 0;
        point.quality = point.boolValue ? 0x80 : 0x20;
        points.push_back(point);
      }
      return points;
    });
    session->Start(std::move(sockets.session_socket));
    std::jthread sessionThread = ModuleManager::StartModuleThread(IEC104LibInfo.LIB_NAME, [&]() { io->run(); });
    struct SessionCleanup {
      std::shared_ptr<IEC104::TcpSession> session;
      std::shared_ptr<boost::asio::io_context> io;
      ~SessionCleanup() {
        session->Stop();
        io->stop();
      }
    } cleanup{session, io};

    constexpr std::chrono::milliseconds timeout{2000};
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
    const auto startCon = ReadApduWithTimeout(sockets.peer_socket, timeout, "启动数据传输确认");
    ASSERT_EQ(startCon.size(), 6u);
    ASSERT_EQ(startCon[2], kUStartDtCon);

    const auto request = BuildIFrame(0, 0, BuildInterrogationAsdu(kCotActivation, kQoiStation));
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));
    const auto actCon = ReadApduWithTimeout(sockets.peer_socket, timeout, "总召确认");
    ASSERT_EQ(actCon.size(), 16u);
    ASSERT_EQ(actCon[6], kTypeIdInterrogationCmd);
    ASSERT_EQ(actCon[8], kCotActivationCon);

    uint32_t nextIoa = 1;
    for (const size_t count : scenario.framePointCounts) {
      const auto apdu = ReadApduWithTimeout(sockets.peer_socket, timeout, "总召遥信");
      ASSERT_EQ(apdu.size(), 15u + count);
      EXPECT_LE(apdu.size() - 6u, scenario.maxAsduBytes);
      EXPECT_EQ(apdu[6], kTypeIdSinglePoint);
      EXPECT_EQ(apdu[7], 0x80u | count);
      EXPECT_EQ(apdu[8], kCotInterrogatedByStation);
      const uint32_t firstIoa = static_cast<uint32_t>(apdu[12]) |
                                (static_cast<uint32_t>(apdu[13]) << 8) |
                                (static_cast<uint32_t>(apdu[14]) << 16);
      EXPECT_EQ(firstIoa, nextIoa);
      for (size_t i = 0; i < count; ++i, ++nextIoa) {
        EXPECT_EQ(apdu[15 + i], nextIoa % 2 != 0 ? 0x81 : 0x20) << "IOA=" << nextIoa;
      }
    }
    EXPECT_EQ(nextIoa, scenario.pointCount + 1);

    const auto actTerm = ReadApduWithTimeout(sockets.peer_socket, timeout, "总召结束");
    ASSERT_EQ(actTerm.size(), 16u);
    EXPECT_EQ(actTerm[6], kTypeIdInterrogationCmd);
    EXPECT_EQ(actTerm[8], kCotActivationTermination);
  }
}

// 验证：延迟的 S 帧确认会由 t2 超时触发。
TEST(IEC104TcpSessionTest, DelayedAckUsesT2Timer) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("t2-ack", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 2);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  const std::vector<uint8_t> dummy_asdu = {0xFF, 0x01, 0x00, 0x00, 0x00, 0x00};
  auto i_frame = BuildIFrame(0, 0, dummy_asdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(i_frame));

  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  auto s_frame = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "S_FRAME");
  ASSERT_FALSE(s_frame.empty());
  EXPECT_EQ(FrameTypeOf(s_frame), FrameType::S);
  EXPECT_EQ(ParseSeq(s_frame, 4), 1);

  session->Stop();
  io->stop();
}

// 验证遥控预置后执行会回调命令并发送确认报文。
TEST(IEC104TcpSessionTest, SingleCommandSelectExecute) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("cmd-select-execute", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
  });

  std::promise<IEC104::CommandValue> cmdPromise;
  session->SetCommandCallback([&](const IEC104::CommandValue& cv) {
    cmdPromise.set_value(cv);
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto select_asdu = BuildSingleCommandAsdu(100, true, true, kCotActivation);
  auto select_frame = BuildIFrame(0, 0, select_asdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(select_frame));

  auto select_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SELECT_CON");
  ASSERT_FALSE(select_con.empty());
  ASSERT_EQ(FrameTypeOf(select_con), FrameType::I);
  ASSERT_GT(select_con.size(), 6u);
  EXPECT_EQ(select_con[6], kTypeIdSingleCommand);
  EXPECT_EQ(static_cast<uint8_t>(select_con[8] & 0x3F), kCotActivationCon);

  auto exec_asdu = BuildSingleCommandAsdu(100, true, false, kCotActivation);
  auto exec_frame = BuildIFrame(1, 0, exec_asdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(exec_frame));

  auto exec_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "EXEC_CON");
  ASSERT_FALSE(exec_con.empty());
  EXPECT_EQ(exec_con[6], kTypeIdSingleCommand);
  EXPECT_EQ(static_cast<uint8_t>(exec_con[8] & 0x3F), kCotActivationCon);

  auto exec_term = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "EXEC_TERM");
  ASSERT_FALSE(exec_term.empty());
  EXPECT_EQ(exec_term[6], kTypeIdSingleCommand);
  EXPECT_EQ(static_cast<uint8_t>(exec_term[8] & 0x3F), kCotActivationTermination);

  auto future = cmdPromise.get_future();
  auto status = future.wait_for(std::chrono::milliseconds(500));
  ASSERT_EQ(status, std::future_status::ready);
  auto cmd = future.get();
  EXPECT_EQ(cmd.ioa, 100u);
  EXPECT_EQ(cmd.type, IEC104Proto::POINT_TYPE_SINGLE);
  EXPECT_TRUE(cmd.boolValue);

  session->Stop();
  io->stop();
}

// 验证选择执行点位收到未预置的 S/E=0 时返回否定确认且不触发业务回调。
TEST(IEC104TcpSessionTest, SelectExecuteRejectsExecuteWithoutSelect) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("cmd-execute-only", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
  });

  std::atomic<bool> called{false};
  session->SetCommandCallback([&](const IEC104::CommandValue&) {
    called = true;
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto exec_asdu = BuildSingleCommandAsdu(200, false, false, kCotActivation);
  auto exec_frame = BuildIFrame(0, 0, exec_asdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(exec_frame));

  auto exec_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "EXEC_CON_NEGATIVE");
  ASSERT_FALSE(exec_con.empty());
  ASSERT_EQ(FrameTypeOf(exec_con), FrameType::I);
  ASSERT_GT(exec_con.size(), 6u);
  EXPECT_EQ(exec_con[6], kTypeIdSingleCommand);
  EXPECT_EQ(static_cast<uint8_t>(exec_con[8] & 0x3F), kCotActivationCon);
  EXPECT_NE(exec_con[8] & kCotNegative, 0);

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(called.load());
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  session->Stop();
  io->stop();
}

// 验证直接执行点位收到裸 S/E=0 单点遥控时执行并返回肯定确认。
TEST(IEC104TcpSessionTest, SingleCommandDirectExecute) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("single-direct-execute", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_DIRECT;
  });

  std::atomic<int> callCount{0};
  session->SetCommandCallback([&](const IEC104::CommandValue&) {
    ++callCount;
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildSingleCommandAsdu(201, false, false, kCotActivation))));
  auto execCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SINGLE_DIRECT_CON");
  auto execTerm = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SINGLE_DIRECT_TERM");
  ASSERT_GE(execCon.size(), 16u);
  ASSERT_GE(execTerm.size(), 16u);
  EXPECT_EQ(execCon[6], kTypeIdSingleCommand);
  EXPECT_EQ(execCon[8] & kCotNegative, 0);
  EXPECT_EQ(static_cast<uint8_t>(execTerm[8] & 0x3F), kCotActivationTermination);
  EXPECT_EQ(callCount.load(), 1);

  session->Stop();
  io->stop();
}

// 验证双点遥控预置后执行会保留 Type ID 和 DCO 状态并回调命令。
TEST(IEC104TcpSessionTest, DoubleCommandSelectExecute) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("double-select-execute", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
  });

  std::promise<IEC104::CommandValue> cmdPromise;
  session->SetCommandCallback([&](const IEC104::CommandValue& cv) {
    cmdPromise.set_value(cv);
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildDoubleCommandAsdu(300, 2, true, kCotActivation))));
  auto selectCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_SELECT_CON");
  ASSERT_GE(selectCon.size(), 16u);
  EXPECT_EQ(selectCon[6], kTypeIdDoubleCommand);
  EXPECT_EQ(selectCon[15] & 0x83, 0x82);

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(1, 0, BuildDoubleCommandAsdu(300, 2, false, kCotActivation))));
  auto execCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_EXEC_CON");
  ASSERT_GE(execCon.size(), 16u);
  EXPECT_EQ(execCon[6], kTypeIdDoubleCommand);
  EXPECT_EQ(execCon[15] & 0x83, 0x02);
  auto execTerm = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_EXEC_TERM");
  ASSERT_GE(execTerm.size(), 16u);
  EXPECT_EQ(execTerm[6], kTypeIdDoubleCommand);

  auto future = cmdPromise.get_future();
  ASSERT_EQ(future.wait_for(std::chrono::milliseconds(500)), std::future_status::ready);
  const auto command = future.get();
  EXPECT_EQ(command.ioa, 300u);
  EXPECT_EQ(command.type, IEC104Proto::POINT_TYPE_SINGLE);
  EXPECT_EQ(command.remoteControlType, IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE);
  EXPECT_EQ(command.controlValue, 2);
  EXPECT_TRUE(command.boolValue);

  session->Stop();
  io->stop();
}

// 验证未预置的 S/E=0 双点遥控按直接执行处理并回调 DCO 状态。
TEST(IEC104TcpSessionTest, DoubleCommandDirectExecute) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("double-direct-execute", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_DIRECT;
  });

  std::promise<IEC104::CommandValue> cmdPromise;
  session->SetCommandCallback([&](const IEC104::CommandValue& cv) {
    cmdPromise.set_value(cv);
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildDoubleCommandAsdu(302, 1, false, kCotActivation))));
  auto execCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_DIRECT_CON");
  auto execTerm = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_DIRECT_TERM");
  ASSERT_GE(execCon.size(), 16u);
  ASSERT_GE(execTerm.size(), 16u);
  EXPECT_EQ(execCon[6], kTypeIdDoubleCommand);
  EXPECT_EQ(execCon[8] & kCotNegative, 0);
  EXPECT_EQ(execCon[15] & 0x83, 0x01);
  EXPECT_EQ(static_cast<uint8_t>(execTerm[8] & 0x3F), kCotActivationTermination);

  auto future = cmdPromise.get_future();
  ASSERT_EQ(future.wait_for(std::chrono::milliseconds(500)), std::future_status::ready);
  const auto command = future.get();
  EXPECT_EQ(command.remoteControlType, IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE);
  EXPECT_EQ(command.controlValue, 1);
  EXPECT_FALSE(command.boolValue);

  session->Stop();
  io->stop();
}

// 验证直接执行点位也允许完整的选择后执行流程，并最终只回调一次业务命令。
TEST(IEC104TcpSessionTest, DirectExecuteAcceptsSelectExecuteFlow) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("direct-select-flow", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandExecutionModeCallback([](uint32_t) {
    return IEC104Proto::COMMAND_EXECUTION_MODE_DIRECT;
  });

  std::atomic<int> callCount{0};
  session->SetCommandCallback([&](const IEC104::CommandValue&) {
    ++callCount;
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildSingleCommandAsdu(304, true, true, kCotActivation))));
  auto selectCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DIRECT_SELECT_CON");
  ASSERT_GE(selectCon.size(), 16u);
  EXPECT_EQ(selectCon[6], kTypeIdSingleCommand);
  EXPECT_EQ(selectCon[8] & kCotNegative, 0);
  EXPECT_EQ(selectCon[15] & 0x81, 0x81);

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(1, 0, BuildSingleCommandAsdu(304, true, false, kCotActivation))));
  auto execCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DIRECT_EXEC_CON");
  auto execTerm = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DIRECT_EXEC_TERM");
  ASSERT_GE(execCon.size(), 16u);
  ASSERT_GE(execTerm.size(), 16u);
  EXPECT_EQ(execCon[6], kTypeIdSingleCommand);
  EXPECT_EQ(execCon[8] & kCotNegative, 0);
  EXPECT_EQ(execTerm[6], kTypeIdSingleCommand);
  EXPECT_EQ(static_cast<uint8_t>(execTerm[8] & 0x3F), kCotActivationTermination);
  EXPECT_EQ(callCount.load(), 1);

  session->Stop();
  io->stop();
}

// 验证双点遥控拒绝 DCO=0/3 非法状态且不会触发业务回调。
TEST(IEC104TcpSessionTest, DoubleCommandRejectsInvalidState) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("double-invalid-state", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  std::atomic<bool> called{false};
  session->SetCommandCallback([&](const IEC104::CommandValue&) {
    called = true;
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildDoubleCommandAsdu(301, 3, false, kCotActivation))));
  auto negativeCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_INVALID_CON");
  ASSERT_GE(negativeCon.size(), 16u);
  EXPECT_EQ(negativeCon[6], kTypeIdDoubleCommand);
  EXPECT_NE(negativeCon[8] & kCotNegative, 0);
  EXPECT_EQ(negativeCon[15] & 0x03, 0x03);
  EXPECT_FALSE(called.load());

  session->Stop();
  io->stop();
}

// 验证已预置遥控存在时，值不一致的执行帧被否定且不会降级为直接执行。
TEST(IEC104TcpSessionTest, RemoteControlRejectsMismatchedSelectedValue) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("remote-control-mismatch", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  std::atomic<bool> called{false};
  session->SetCommandCallback([&](const IEC104::CommandValue&) {
    called = true;
    return IEC104::CommandResult{};
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON").empty());
  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(0, 0, BuildSingleCommandAsdu(303, true, true, kCotActivation))));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SELECT_CON").empty());

  boost::asio::write(sockets.peer_socket,
                     boost::asio::buffer(BuildIFrame(1, 0, BuildSingleCommandAsdu(303, false, false, kCotActivation))));
  auto negativeCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "MISMATCH_CON");
  ASSERT_GE(negativeCon.size(), 16u);
  EXPECT_NE(negativeCon[8] & kCotNegative, 0);
  EXPECT_FALSE(called.load());

  session->Stop();
  io->stop();
}

// 验证主站按遥控类型和执行方式编码直接双点命令及单点选择执行命令。
TEST(IEC104TcpSessionTest, SendsConfiguredRemoteControlCommands) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("send-remote-control", IEC104Proto::ROLE_CLIENT, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, true);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_ACT").empty());
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtCon)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "INTERROGATION").empty());

  session->SendRemoteControl(400,
                             IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE,
                             1,
                             IEC104Proto::COMMAND_EXECUTION_MODE_DIRECT);
  auto direct = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "DOUBLE_DIRECT");
  ASSERT_GE(direct.size(), 16u);
  EXPECT_EQ(direct[6], kTypeIdDoubleCommand);
  EXPECT_EQ(direct[15] & 0x83, 0x01);

  session->SendRemoteControl(401,
                             IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE,
                             1,
                             IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE);
  auto select = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SINGLE_SELECT");
  ASSERT_GE(select.size(), 16u);
  EXPECT_EQ(select[6], kTypeIdSingleCommand);
  EXPECT_EQ(select[15] & 0x81, 0x81);
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  auto selectCon = BuildSingleCommandAsdu(401, true, true, kCotActivationCon);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildIFrame(0, 0, selectCon)));
  auto execute = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SINGLE_EXECUTE");
  ASSERT_GE(execute.size(), 16u);
  EXPECT_EQ(execute[6], kTypeIdSingleCommand);
  EXPECT_EQ(execute[15] & 0x81, 0x01);

  session->Stop();
  io->stop();
}

// 验证设点执行被业务拒绝时返回否定确认且不发送执行结束。
TEST(IEC104TcpSessionTest, SetpointCommandRejectedByCallback) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("setpoint-reject", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);

  std::promise<IEC104::CommandValue> cmdPromise;
  session->SetCommandCallback([&](const IEC104::CommandValue& cv) {
    cmdPromise.set_value(cv);
    IEC104::CommandResult result;
    result.accepted = false;
    result.reason = "测试拒绝";
    return result;
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_CON");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto exec_asdu = BuildSetpointCommandAsdu(300, 123.5F, false, kCotActivation);
  auto exec_frame = BuildIFrame(0, 0, exec_asdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(exec_frame));

  auto exec_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SETPOINT_EXEC_CON_NEGATIVE");
  ASSERT_FALSE(exec_con.empty());
  ASSERT_EQ(FrameTypeOf(exec_con), FrameType::I);
  ASSERT_GT(exec_con.size(), 6u);
  EXPECT_EQ(exec_con[6], kTypeIdSetpointShort);
  EXPECT_EQ(static_cast<uint8_t>(exec_con[8] & 0x3F), kCotActivationCon);
  EXPECT_NE(exec_con[8] & kCotNegative, 0);
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  auto future = cmdPromise.get_future();
  auto status = future.wait_for(std::chrono::milliseconds(500));
  ASSERT_EQ(status, std::future_status::ready);
  auto cmd = future.get();
  EXPECT_EQ(cmd.ioa, 300u);
  EXPECT_EQ(cmd.type, IEC104Proto::POINT_TYPE_FLOAT);
  EXPECT_DOUBLE_EQ(cmd.doubleValue, 123.5);

  session->Stop();
  io->stop();
}

// 验证 IOA25089 的三组设点命令确认帧均回显当前命令的原始 FLOAT 字节。
TEST(IEC104TcpSessionTest, 设点确认回显三组原始浮点字节) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("setpoint-raw-float-confirm", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandCallback([](const IEC104::CommandValue&) { return IEC104::CommandResult{}; });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "设点确认测试启动确认");
  ASSERT_FALSE(start_con.empty());
  ASSERT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  struct SetpointInput {
    float value;
    std::array<uint8_t, 4> raw;
  };
  const std::array<SetpointInput, 3> inputs = {{
      {0.143577F, {0xD9, 0x05, 0x13, 0x3E}},
      {0.146034F, {0xF0, 0x89, 0x15, 0x3E}},
      {0.145029F, {0x7B, 0x82, 0x14, 0x3E}},
  }};

  for (size_t i = 0; i < inputs.size(); ++i) {
    auto request = BuildIFrame(static_cast<uint16_t>(i), 0,
                                BuildSetpointCommandAsdu(25089, inputs[i].value, false, kCotActivation));
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));

    auto activation_con = ReadApduWithTimeout(
        sockets.peer_socket, std::chrono::milliseconds(2000), "设点肯定激活确认");
    auto termination = ReadApduWithTimeout(
        sockets.peer_socket, std::chrono::milliseconds(2000), "设点肯定激活终止");
    ASSERT_FALSE(activation_con.empty());
    ASSERT_FALSE(termination.empty());
    ExpectSetpointConfirmation(activation_con, kCotActivationCon, true, inputs[i].raw);
    ExpectSetpointConfirmation(termination, kCotActivationTermination, true, inputs[i].raw);
  }

  session->Stop();
  io->stop();
}

// 验证业务拒绝时返回负 COT7，且负确认仍携带被拒绝命令的 FLOAT 字节。
TEST(IEC104TcpSessionTest, 业务拒绝设点确认回显当前命令) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("setpoint-reject-current-value", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandCallback([](const IEC104::CommandValue&) {
    IEC104::CommandResult result;
    result.accepted = false;
    result.reason = "测试拒绝";
    return result;
  });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "拒绝测试启动确认").empty());

  const auto request = BuildIFrame(
      0, 0, BuildSetpointCommandAsdu(25089, 0.146034F, false, kCotActivation));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));
  auto negative_con = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "设点负激活确认");
  ASSERT_FALSE(negative_con.empty());
  ExpectSetpointConfirmation(negative_con,
                             kCotActivationCon,
                             false,
                             {0xF0, 0x89, 0x15, 0x3E});
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  session->Stop();
  io->stop();
}

// 验证连续排队的旧 0.6 设点帧与新命令确认不会发生顺序和值串用。
TEST(IEC104TcpSessionTest, 设点确认队列不串用旧的零点六浮点值) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("setpoint-confirm-queue-order", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.mutable_apci()->set_k(1);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandCallback([](const IEC104::CommandValue&) { return IEC104::CommandResult{}; });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "队列测试启动确认").empty());

  const auto old_frame = BuildIFrame(
      0, 0, BuildSetpointCommandAsdu(25089, 0.6F, false, kCotActivation));
  const auto new_frame = BuildIFrame(
      1, 0, BuildSetpointCommandAsdu(25089, 0.143577F, false, kCotActivation));
  std::vector<uint8_t> queued_frames = old_frame;
  queued_frames.insert(queued_frames.end(), new_frame.begin(), new_frame.end());
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(queued_frames));

  const std::array<uint8_t, 4> old_raw = {0x9A, 0x99, 0x19, 0x3F};
  const std::array<uint8_t, 4> new_raw = {0xD9, 0x05, 0x13, 0x3E};
  auto old_activation_con = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "旧设点肯定激活确认");
  ASSERT_FALSE(old_activation_con.empty());
  EXPECT_EQ(ParseSeq(old_activation_con, 2), 0u);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(1)));
  auto old_termination = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "旧设点肯定激活终止");
  ASSERT_FALSE(old_termination.empty());
  EXPECT_EQ(ParseSeq(old_termination, 2), 1u);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(2)));
  auto new_activation_con = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "新设点肯定激活确认");
  ASSERT_FALSE(new_activation_con.empty());
  EXPECT_EQ(ParseSeq(new_activation_con, 2), 2u);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(3)));
  auto new_termination = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "新设点肯定激活终止");
  ASSERT_FALSE(new_termination.empty());
  EXPECT_EQ(ParseSeq(new_termination, 2), 3u);
  ExpectSetpointConfirmation(old_activation_con, kCotActivationCon, true, old_raw);
  ExpectSetpointConfirmation(old_termination, kCotActivationTermination, true, old_raw);
  ExpectSetpointConfirmation(new_activation_con, kCotActivationCon, true, new_raw);
  ExpectSetpointConfirmation(new_termination, kCotActivationTermination, true, new_raw);
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  session->Stop();
  io->stop();
}

// 验证发送窗口释放后，遥调确认优先于已经排队的遥测报文。
TEST(IEC104TcpSessionTest, ControlConfirmationPrecedesQueuedTelemetry) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("control-priority-over-telemetry", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.mutable_apci()->set_k(1);
  config.set_point_batch_window_ms(1);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetCommandCallback([](const IEC104::CommandValue&) { return IEC104::CommandResult{}; });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  ASSERT_FALSE(ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "控制优先级启动确认").empty());

  IEC104::PointValue firstPoint;
  firstPoint.ioa = 4002;
  firstPoint.type = IEC104Proto::POINT_TYPE_FLOAT;
  firstPoint.doubleValue = 1.0;
  session->SendPointValue(firstPoint, kCotSpontaneous);
  auto firstTelemetry = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "首个遥测报文");
  ASSERT_FALSE(firstTelemetry.empty());
  ASSERT_EQ(FrameTypeOf(firstTelemetry), FrameType::I);
  EXPECT_EQ(firstTelemetry[6], kTypeIdMeasuredValueShort);
  EXPECT_EQ(ParseSeq(firstTelemetry, 2), 0u);

  IEC104::PointValue secondPoint;
  secondPoint.ioa = 4003;
  secondPoint.type = IEC104Proto::POINT_TYPE_FLOAT;
  secondPoint.doubleValue = 2.0;
  session->SendPointValue(secondPoint, kCotSpontaneous);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(100)));

  const std::array<uint8_t, 4> commandRaw = {0xD9, 0x05, 0x13, 0x3E};
  boost::asio::write(
      sockets.peer_socket,
      boost::asio::buffer(BuildIFrame(0, 0,
                                      BuildSetpointCommandAsdu(25089, 0.143577F, false, kCotActivation))));

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(1)));
  auto activationCon = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "遥调激活确认");
  ASSERT_FALSE(activationCon.empty());
  EXPECT_EQ(ParseSeq(activationCon, 2), 1u);
  ExpectSetpointConfirmation(activationCon, kCotActivationCon, true, commandRaw);

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(2)));
  auto termination = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "遥调激活结束");
  ASSERT_FALSE(termination.empty());
  EXPECT_EQ(ParseSeq(termination, 2), 2u);
  ExpectSetpointConfirmation(termination, kCotActivationTermination, true, commandRaw);

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(3)));
  auto secondTelemetry = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "排队遥测报文");
  ASSERT_FALSE(secondTelemetry.empty());
  ASSERT_EQ(FrameTypeOf(secondTelemetry), FrameType::I);
  EXPECT_EQ(secondTelemetry[6], kTypeIdMeasuredValueShort);
  EXPECT_EQ(ParseSeq(secondTelemetry, 2), 3u);
  ASSERT_GE(secondTelemetry.size(), 20u);
  EXPECT_EQ(static_cast<uint32_t>(secondTelemetry[12]) |
                (static_cast<uint32_t>(secondTelemetry[13]) << 8) |
                (static_cast<uint32_t>(secondTelemetry[14]) << 16),
            4003u);

  session->Stop();
  io->stop();
}

// 验证 point_with_time=false 时上送点值使用不带时标类型。
TEST(IEC104TcpSessionTest, PointWithoutTimeUsesNoTimestampTypes) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("point-no-time", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.set_point_batch_window_ms(1);
  config.set_point_with_time(false);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "启动确认");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  IEC104::PointValue mv;
  mv.ioa = 1;
  mv.type = IEC104Proto::POINT_TYPE_FLOAT;
  mv.doubleValue = 1.23;
  mv.quality = 0;
  session->SendPointValue(mv, kCotSpontaneous);

  auto mv_apdu = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "遥测无时标");
  ASSERT_FALSE(mv_apdu.empty());
  ASSERT_EQ(FrameTypeOf(mv_apdu), FrameType::I);
  ASSERT_GT(mv_apdu.size(), 6u);
  EXPECT_EQ(mv_apdu[6], kTypeIdMeasuredValueShort);

  IEC104::PointValue sv;
  sv.ioa = 2;
  sv.type = IEC104Proto::POINT_TYPE_SINGLE;
  sv.boolValue = true;
  sv.quality = 0;
  session->SendPointValue(sv, kCotSpontaneous);

  auto sp_apdu = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "单点无时标");
  ASSERT_FALSE(sp_apdu.empty());
  ASSERT_EQ(FrameTypeOf(sp_apdu), FrameType::I);
  ASSERT_GT(sp_apdu.size(), 6u);
  EXPECT_EQ(sp_apdu[6], kTypeIdSinglePoint);

  session->Stop();
  io->stop();
}

// 验证 point_with_time=true 时上送点值使用带时标类型。
TEST(IEC104TcpSessionTest, PointWithTimeUsesTimestampTypes) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("point-with-time", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.set_point_batch_window_ms(1);
  config.set_point_with_time(true);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(start_act));

  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "启动确认");
  ASSERT_FALSE(start_con.empty());
  EXPECT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  IEC104::PointValue mv;
  mv.ioa = 1;
  mv.type = IEC104Proto::POINT_TYPE_FLOAT;
  mv.doubleValue = 2.34;
  mv.quality = 0;
  mv.tsMs = 1710000000000;
  session->SendPointValue(mv, kCotSpontaneous);

  auto mv_apdu = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "遥测带时标");
  ASSERT_FALSE(mv_apdu.empty());
  ASSERT_EQ(FrameTypeOf(mv_apdu), FrameType::I);
  ASSERT_GT(mv_apdu.size(), 6u);
  EXPECT_EQ(mv_apdu[6], kTypeIdMeasuredValueShortWithTime);

  IEC104::PointValue sv;
  sv.ioa = 2;
  sv.type = IEC104Proto::POINT_TYPE_SINGLE;
  sv.boolValue = true;
  sv.quality = 0;
  sv.tsMs = 1710000000000;
  session->SendPointValue(sv, kCotSpontaneous);

  auto sp_apdu = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "单点带时标");
  ASSERT_FALSE(sp_apdu.empty());
  ASSERT_EQ(FrameTypeOf(sp_apdu), FrameType::I);
  ASSERT_GT(sp_apdu.size(), 6u);
  EXPECT_EQ(sp_apdu[6], kTypeIdSinglePointWithTime);

  session->Stop();
  io->stop();
}

// 验证：合包窗口内同一遥测点保留每次品质转换，同品质的重复采样只发送最新值。
TEST(IEC104TcpSessionTest, PointDedupePreservesQualityTransitions) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("point-quality-dedupe", IEC104Proto::ROLE_SERVER, 5, 5, 1, 5, 8);
  config.set_point_batch_window_ms(500);
  config.set_point_dedupe(true);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(IEC104LibInfo.LIB_NAME, [&]() { io->run(); });
  struct Cleanup {
    std::shared_ptr<IEC104::TcpSession> session;
    std::shared_ptr<boost::asio::io_context> io;
    ~Cleanup() { session->Stop(); io->stop(); }
  } cleanup{session, io};
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  const auto start = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "数据传输激活确认");
  ASSERT_EQ(start.size(), 6u);
  ASSERT_EQ(start[2], kUStartDtCon);

  IEC104::PointValue value;
  value.ioa = 100;
  value.type = IEC104Proto::POINT_TYPE_FLOAT;
  value.doubleValue = 99.0;
  session->SendPointValue(value, kCotSpontaneous);
  value.doubleValue = 100.0;
  session->SendPointValue(value, kCotSpontaneous);
  for (const uint8_t flags : {0x40, 0xC0, 0}) {
    value.quality = flags;
    session->SendPointValue(value, kCotSpontaneous);
  }

  for (const uint8_t flags : {0, 0x40, 0xC0, 0}) {
    const auto apdu = ReadApduWithTimeout(
        sockets.peer_socket, std::chrono::milliseconds(2000), "同点品质变化遥测");
    ASSERT_EQ(apdu.size(), 20u);
    EXPECT_EQ(apdu[6], kTypeIdMeasuredValueShort);
    EXPECT_EQ(apdu[19], flags);
    float actual = 0;
    std::memcpy(&actual, apdu.data() + 15, sizeof(actual));
    EXPECT_FLOAT_EQ(actual, 100.0F);
  }
}

// 验证周期快照仅在 STARTDT 激活后提交，STOPDT 后拒绝，恢复不会发送暂停期间的旧快照。
TEST(IEC104TcpSessionTest, PeriodicSnapshotRequiresActiveDataTransfer) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);
  auto config = MakeConfig("periodic-snapshot-gate", IEC104Proto::ROLE_SERVER, 5, 5, 1, 5, 8);
  config.set_point_with_time(true);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(IEC104LibInfo.LIB_NAME, [&]() { io->run(); });
  struct Cleanup {
    std::shared_ptr<IEC104::TcpSession> session;
    std::shared_ptr<boost::asio::io_context> io;
    ~Cleanup() { session->Stop(); io->stop(); }
  } cleanup{session, io};
  auto syncIo = [&]() {
    auto barrier = std::make_shared<std::promise<void>>();
    auto done = barrier->get_future();
    boost::asio::post(*io, [barrier]() { barrier->set_value(); });
    EXPECT_EQ(done.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  };
  IEC104::PointValue value;
  value.ioa = 100;
  value.type = IEC104Proto::POINT_TYPE_FLOAT;
  value.doubleValue = 1.0;
  EXPECT_FALSE(session->IsDataTransferActive());
  EXPECT_FALSE(session->SendPointValuesWithoutTime({value}, kCotSpontaneous, true));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  const auto start = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "周期快照激活确认");
  ASSERT_EQ(start.size(), 6u);
  syncIo();
  EXPECT_TRUE(session->IsDataTransferActive());
  ASSERT_TRUE(session->SendPointValuesWithoutTime({value}, kCotSpontaneous, true));
  const auto first = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "首批周期快照");
  ASSERT_EQ(first.size(), 20u);
  EXPECT_EQ(first[6], kTypeIdMeasuredValueShort);
  EXPECT_EQ(first[8] & 0x3F, kCotSpontaneous);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(1)));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(0x13)));
  const auto stop = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "周期快照停止确认");
  ASSERT_EQ(stop.size(), 6u);
  EXPECT_EQ(stop[2], 0x23);
  syncIo();
  EXPECT_FALSE(session->IsDataTransferActive());
  EXPECT_FALSE(session->SendPointValuesWithoutTime({value}, kCotSpontaneous, true));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  const auto resume = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "周期快照恢复确认");
  ASSERT_EQ(resume.size(), 6u);
  syncIo();
  value.doubleValue = 2.0;
  ASSERT_TRUE(session->SendPointValuesWithoutTime({value}, kCotSpontaneous, true));
  const auto latest = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "最新周期快照");
  ASSERT_EQ(latest.size(), 20u);
  const uint32_t bits = static_cast<uint32_t>(latest[15]) | (static_cast<uint32_t>(latest[16]) << 8) |
      (static_cast<uint32_t>(latest[17]) << 16) | (static_cast<uint32_t>(latest[18]) << 24);
  float sentValue = 0;
  std::memcpy(&sentValue, &bits, sizeof(sentValue));
  EXPECT_FLOAT_EQ(sentValue, 2.0f);
}

// 验证显式无时标混合快照不受连接时标开关影响，重复提交不丢点，普通上送和真实 SOE 的时标语义保持不变。
TEST(IEC104TcpSessionTest, ExplicitSnapshotWithoutTimePreservesConfiguredPointAndSoeTypes) {
  for (const bool withTime : {false, true}) {
    SCOPED_TRACE(withTime ? "连接启用时标" : "连接关闭时标");
    auto io = std::make_shared<boost::asio::io_context>();
    auto sockets = MakeConnectedSockets(*io);
    auto config = MakeConfig("explicit-snapshot-no-time", IEC104Proto::ROLE_SERVER, 5, 5, 1, 5, 8);
    config.set_point_with_time(withTime);
    config.set_point_dedupe(true);
    config.set_point_batch_window_ms(1);
    auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
    session->Start(std::move(sockets.session_socket));
    std::jthread sessionThread = ModuleManager::StartModuleThread(
        IEC104LibInfo.LIB_NAME, [&]() { io->run(); });
    struct SessionCleanup {
      std::shared_ptr<IEC104::TcpSession> session;
      std::shared_ptr<boost::asio::io_context> io;
      ~SessionCleanup() {
        session->Stop();
        io->stop();
      }
    } cleanup{session, io};

    boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
    const auto startCon = ReadApduWithTimeout(
        sockets.peer_socket, std::chrono::milliseconds(2000), "无时标快照启动确认");
    ASSERT_EQ(startCon.size(), 6u);
    ASSERT_EQ(startCon[2], kUStartDtCon);

    std::vector<IEC104::PointValue> snapshot;
    auto addSingle = [&](uint32_t ioa, bool value, uint8_t quality) {
      IEC104::PointValue point;
      point.ioa = ioa;
      point.type = IEC104Proto::POINT_TYPE_SINGLE;
      point.boolValue = value;
      point.quality = quality;
      point.tsMs = 1710000000000;
      snapshot.push_back(point);
    };
    auto addFloat = [&](uint32_t ioa, double value, uint8_t quality) {
      IEC104::PointValue point;
      point.ioa = ioa;
      point.type = IEC104Proto::POINT_TYPE_FLOAT;
      point.doubleValue = value;
      point.quality = quality;
      point.tsMs = 1710000000000;
      snapshot.push_back(point);
    };
    // 混排连续地址与离散地址，分别验证 SQ=1 和 SQ=0 的实际线格式。
    addSingle(8, false, 0x20);
    addFloat(16386, -2.5, 0x10);
    addSingle(2, false, 0x80);
    addSingle(5, true, 0x40);
    addFloat(16385, 1.25, 0x80);
    addSingle(1, true, 0x00);

    uint16_t nextSendSeq = 0;
    auto expectSnapshot = [&]() {
      std::vector<uint32_t> receivedIoas;
      bool sawSq0 = false;
      bool sawSq1 = false;
      for (int frameIndex = 0; frameIndex < 3; ++frameIndex) {
        const auto apdu = ReadApduWithTimeout(
            sockets.peer_socket, std::chrono::milliseconds(2000), "无时标混合快照报文");
        ASSERT_GE(apdu.size(), 16u);
        ASSERT_EQ(FrameTypeOf(apdu), FrameType::I);
        EXPECT_EQ(ParseSeq(apdu, 2), nextSendSeq++);
        const bool isFloat = apdu[6] == kTypeIdMeasuredValueShort;
        ASSERT_TRUE(isFloat || apdu[6] == kTypeIdSinglePoint) << "快照只能使用类型 1 或类型 13";
        EXPECT_EQ(apdu[8] & 0x3F, kCotSpontaneous);
        EXPECT_EQ(apdu[10], 1u);
        EXPECT_EQ(apdu[11], 0u);
        const bool sequential = (apdu[7] & 0x80) != 0;
        sawSq0 |= !sequential;
        sawSq1 |= sequential;
        const size_t count = apdu[7] & 0x7F;
        ASSERT_GT(count, 0u);
        const size_t valueSize = isFloat ? 5u : 1u;
        ASSERT_EQ(apdu.size(), 12u + (sequential ? 3u : 0u) + count * (valueSize + (sequential ? 0u : 3u)))
            << "快照报文长度必须不包含 CP56Time2a 时标";
        auto readIoa = [&](size_t offset) {
          return static_cast<uint32_t>(apdu[offset]) |
              (static_cast<uint32_t>(apdu[offset + 1]) << 8) |
              (static_cast<uint32_t>(apdu[offset + 2]) << 16);
        };
        size_t offset = 12;
        const uint32_t firstIoa = sequential ? readIoa(offset) : 0;
        if (sequential) {
          offset += 3;
        }
        for (size_t i = 0; i < count; ++i) {
          const uint32_t ioa = sequential ? firstIoa + static_cast<uint32_t>(i) : readIoa(offset);
          if (!sequential) {
            offset += 3;
          }
          const auto expected = std::find_if(snapshot.begin(), snapshot.end(), [ioa](const auto &point) {
            return point.ioa == ioa;
          });
          ASSERT_NE(expected, snapshot.end()) << "收到快照之外的 IOA：" << ioa;
          EXPECT_EQ(std::count(receivedIoas.begin(), receivedIoas.end(), ioa), 0) << "快照点被重复发送";
          receivedIoas.push_back(ioa);
          EXPECT_EQ(isFloat, expected->type == IEC104Proto::POINT_TYPE_FLOAT);
          if (isFloat) {
            const uint32_t bits = static_cast<uint32_t>(apdu[offset]) |
                (static_cast<uint32_t>(apdu[offset + 1]) << 8) |
                (static_cast<uint32_t>(apdu[offset + 2]) << 16) |
                (static_cast<uint32_t>(apdu[offset + 3]) << 24);
            float value = 0;
            std::memcpy(&value, &bits, sizeof(value));
            EXPECT_FLOAT_EQ(value, static_cast<float>(expected->doubleValue));
            EXPECT_EQ(apdu[offset + 4], expected->quality);
          } else {
            EXPECT_EQ(apdu[offset] & 0x01, expected->boolValue ? 1 : 0);
            EXPECT_EQ(apdu[offset] & 0xFE, expected->quality);
          }
          offset += valueSize;
        }
      }
      EXPECT_EQ(receivedIoas.size(), snapshot.size());
      EXPECT_TRUE(sawSq0) << "离散点应使用 SQ=0";
      EXPECT_TRUE(sawSq1) << "连续点应使用 SQ=1";
      boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(nextSendSeq)));
    };

    session->SendPointValuesWithoutTime(snapshot, kCotSpontaneous);
    ASSERT_NO_FATAL_FAILURE(expectSnapshot());
    session->SendPointValuesWithoutTime(snapshot, kCotSpontaneous);
    ASSERT_NO_FATAL_FAILURE(expectSnapshot());

    // 显式无时标入口不得改写会话配置，后续普通点值仍遵从原来的时标开关。
    for (const auto &point : {snapshot[1], snapshot[5]}) {
      session->SendPointValue(point, kCotSpontaneous);
      const auto apdu = ReadApduWithTimeout(
          sockets.peer_socket, std::chrono::milliseconds(2000), "快照后的普通点值报文");
      ASSERT_GE(apdu.size(), 16u);
      EXPECT_EQ(ParseSeq(apdu, 2), nextSendSeq++);
      const bool isFloat = point.type == IEC104Proto::POINT_TYPE_FLOAT;
      EXPECT_EQ(apdu[6], isFloat ? (withTime ? kTypeIdMeasuredValueShortWithTime : kTypeIdMeasuredValueShort) : (withTime ? kTypeIdSinglePointWithTime : kTypeIdSinglePoint));
      EXPECT_EQ(apdu.size(), (isFloat ? 20u : 16u) + (withTime ? 7u : 0u));
    }
    IEC104::SoeEvent event;
    event.eventSequence = 1001;
    event.value = snapshot[5];
    session->SendSoe(event);
    const auto soe = ReadApduWithTimeout(
        sockets.peer_socket, std::chrono::milliseconds(2000), "快照后的真实 SOE 报文");
    ASSERT_EQ(soe.size(), 23u);
    EXPECT_EQ(ParseSeq(soe, 2), nextSendSeq++);
    EXPECT_EQ(soe[6], kTypeIdSinglePointWithTime);
    EXPECT_EQ(soe[8] & 0x3F, kCotSpontaneous);
    boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildSFrame(nextSendSeq)));
    EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(100))) << "完整快照之后不应有额外点值";
  }
}

// 验证：SOE 恢复不按 IOA 去重、始终使用带时标单点报文，并由 I/S 帧中的 N(R) 累计确认。
TEST(IEC104TcpSessionTest, ReplaysSoeInOrderAndAcknowledgesByReceiveSequence) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("soe-replay-ack", IEC104Proto::ROLE_SERVER, 2, 2, 1, 5, 8);
  config.set_point_dedupe(true);
  config.set_point_with_time(false);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);

  std::atomic<int> replayCount{0};
  session->SetSoeReplayProvider([&]() {
    replayCount.fetch_add(1);
    IEC104::SoeEvent first;
    first.eventSequence = 101;
    first.value.ioa = 9;
    first.value.type = IEC104Proto::POINT_TYPE_SINGLE;
    first.value.boolValue = true;
    first.value.quality = 0;
    first.value.tsMs = 1710000000001;

    IEC104::SoeEvent second;
    second.eventSequence = 102;
    second.value.ioa = 9;
    second.value.type = IEC104Proto::POINT_TYPE_SINGLE;
    second.value.boolValue = false;
    second.value.quality = 0xC0;
    second.value.tsMs = 1710000000002;
    return std::vector<IEC104::SoeEvent>{first, second};
  });

  std::promise<std::vector<uint64_t>> firstAckPromise;
  std::promise<std::vector<uint64_t>> secondAckPromise;
  std::atomic<int> ackCallbackCount{0};
  session->SetSoeAcknowledgedCallback([&](const std::vector<uint64_t> &sequences) {
    const int index = ackCallbackCount.fetch_add(1);
    if (index == 0) {
      firstAckPromise.set_value(sequences);
    } else if (index == 1) {
      secondAckPromise.set_value(sequences);
    }
  });
  auto firstAckFuture = firstAckPromise.get_future();
  auto secondAckFuture = secondAckPromise.get_future();

  session->Start(std::move(sockets.session_socket));
  std::jthread sessionThread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  IEC104::SoeEvent beforeStartDt;
  beforeStartDt.eventSequence = 102;
  beforeStartDt.value.ioa = 9;
  beforeStartDt.value.type = IEC104Proto::POINT_TYPE_SINGLE;
  beforeStartDt.value.boolValue = false;
  beforeStartDt.value.tsMs = 1710000000002;
  session->SendSoe(beforeStartDt);
  std::promise<void> beforeStartDtHandled;
  auto beforeStartDtFuture = beforeStartDtHandled.get_future();
  boost::asio::post(*io, [&]() { beforeStartDtHandled.set_value(); });
  ASSERT_EQ(beforeStartDtFuture.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);

  auto startAct = BuildUFrame(kUStartDtAct);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(startAct));
  auto startCon = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "SOE 启动确认");
  ASSERT_FALSE(startCon.empty());
  EXPECT_EQ(FrameTypeOf(startCon), FrameType::U);
  EXPECT_EQ(startCon[2], kUStartDtCon);

  auto first = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "第一条 SOE");
  auto second = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "第二条 SOE");
  ASSERT_FALSE(first.empty());
  ASSERT_FALSE(second.empty());
  ASSERT_GT(first.size(), 15u);
  ASSERT_GT(second.size(), 15u);
  EXPECT_EQ(FrameTypeOf(first), FrameType::I);
  EXPECT_EQ(FrameTypeOf(second), FrameType::I);
  EXPECT_EQ(ParseSeq(first, 2), 0u);
  EXPECT_EQ(ParseSeq(second, 2), 1u);
  EXPECT_EQ(first[6], kTypeIdSinglePointWithTime);
  EXPECT_EQ(second[6], kTypeIdSinglePointWithTime);
  EXPECT_EQ(first[15] & 0x01, 0x01);
  EXPECT_EQ(second[15] & 0x01, 0x00);
  EXPECT_EQ(second[15] & 0xF0, 0xC0);

  auto firstAck = BuildSFrame(1);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(firstAck));
  ASSERT_EQ(firstAckFuture.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);
  EXPECT_EQ(firstAckFuture.get(), std::vector<uint64_t>({101}));

  const std::vector<uint8_t> dummyAsdu = {0xFF, 0x01, 0x00, 0x00, 0x00, 0x00};
  auto secondAck = BuildIFrame(0, 2, dummyAsdu);
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(secondAck));
  ASSERT_EQ(secondAckFuture.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);
  EXPECT_EQ(secondAckFuture.get(), std::vector<uint64_t>({102}));

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(startAct));
  auto repeatedStartCon = ReadApduWithTimeout(
      sockets.peer_socket, std::chrono::milliseconds(2000), "重复 SOE 启动确认");
  ASSERT_FALSE(repeatedStartCon.empty());
  EXPECT_EQ(FrameTypeOf(repeatedStartCon), FrameType::U);
  EXPECT_EQ(repeatedStartCon[2], kUStartDtCon);
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));
  EXPECT_EQ(replayCount.load(), 1);
  EXPECT_EQ(ackCallbackCount.load(), 2);

  session->Stop();
  io->stop();
}

// 验证主站角色在服务端模式下也会发送启动帧。
TEST(IEC104TcpSessionTest, MasterRoleSendsStartDtWhenServerRole) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("startdt-master-server", IEC104Proto::ROLE_SERVER, 5, 2, 1, 5, 8);
  config.set_station_role(IEC104Proto::STATION_ROLE_MASTER);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  auto start_act = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "STARTDT_ACT");
  ASSERT_FALSE(start_act.empty());
  EXPECT_EQ(FrameTypeOf(start_act), FrameType::U);
  EXPECT_EQ(start_act[2], kUStartDtAct);

  session->Stop();
  io->stop();
}

// 验证从站角色在客户端模式下不会发送启动帧。
TEST(IEC104TcpSessionTest, SlaveRoleDoesNotSendStartDtWhenClientRole) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("startdt-slave-client", IEC104Proto::ROLE_CLIENT, 5, 2, 1, 5, 8);
  config.set_station_role(IEC104Proto::STATION_ROLE_SLAVE);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, true);
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(300)));

  session->Stop();
  io->stop();
}

// 验证：对时业务拒绝时只返回带负号的激活确认，不发送激活终止。
TEST(IEC104TcpSessionTest, TimeSyncRejectionReturnsNegativeConfirmation) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("time-sync-rejected", IEC104Proto::ROLE_SERVER, 5, 2, 1, 5, 8);
  config.set_station_role(IEC104Proto::STATION_ROLE_SLAVE);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetTimeSyncCallback([](int64_t) { return false; });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "对时启动确认");
  ASSERT_FALSE(start_con.empty());
  ASSERT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto request = BuildIFrame(0, 0, BuildTimeSyncAsdu(kCotActivation));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));

  auto confirmation = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "对时负确认");
  ASSERT_FALSE(confirmation.empty());
  ASSERT_EQ(FrameTypeOf(confirmation), FrameType::I);
  ASSERT_GE(confirmation.size(), 16u);
  EXPECT_EQ(confirmation[6], kTypeIdTimeSyncCmd);
  EXPECT_EQ(static_cast<uint8_t>(confirmation[8] & 0x3F), kCotActivationCon);
  EXPECT_NE(static_cast<uint8_t>(confirmation[8] & kCotNegative), 0);
  EXPECT_FALSE(WaitReadable(sockets.peer_socket, std::chrono::milliseconds(200)));

  session->Stop();
  io->stop();
}

// 验证：对时业务接受时返回激活确认和激活终止两个正确认。
TEST(IEC104TcpSessionTest, TimeSyncAcceptanceReturnsConfirmationAndTermination) {
  auto io = std::make_shared<boost::asio::io_context>();
  auto sockets = MakeConnectedSockets(*io);

  auto config = MakeConfig("time-sync-accepted", IEC104Proto::ROLE_SERVER, 5, 2, 1, 5, 8);
  config.set_station_role(IEC104Proto::STATION_ROLE_SLAVE);
  auto session = std::make_shared<IEC104::TcpSession>(*io, config, false);
  session->SetTimeSyncCallback([](int64_t tsMs) { return tsMs > 0; });
  session->Start(std::move(sockets.session_socket));

  std::jthread session_thread = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [&]() { io->run(); });

  boost::asio::write(sockets.peer_socket, boost::asio::buffer(BuildUFrame(kUStartDtAct)));
  auto start_con = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "对时启动确认");
  ASSERT_FALSE(start_con.empty());
  ASSERT_EQ(FrameTypeOf(start_con), FrameType::U);
  EXPECT_EQ(start_con[2], kUStartDtCon);

  auto request = BuildIFrame(0, 0, BuildTimeSyncAsdu(kCotActivation));
  boost::asio::write(sockets.peer_socket, boost::asio::buffer(request));

  auto confirmation = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "对时激活确认");
  ASSERT_FALSE(confirmation.empty());
  ASSERT_EQ(FrameTypeOf(confirmation), FrameType::I);
  ASSERT_GE(confirmation.size(), 16u);
  EXPECT_EQ(confirmation[6], kTypeIdTimeSyncCmd);
  EXPECT_EQ(static_cast<uint8_t>(confirmation[8] & 0x3F), kCotActivationCon);
  EXPECT_EQ(static_cast<uint8_t>(confirmation[8] & kCotNegative), 0);

  auto termination = ReadApduWithTimeout(sockets.peer_socket, std::chrono::milliseconds(2000), "对时激活终止");
  ASSERT_FALSE(termination.empty());
  ASSERT_EQ(FrameTypeOf(termination), FrameType::I);
  ASSERT_GE(termination.size(), 16u);
  EXPECT_EQ(termination[6], kTypeIdTimeSyncCmd);
  EXPECT_EQ(static_cast<uint8_t>(termination[8] & 0x3F), kCotActivationTermination);
  EXPECT_EQ(static_cast<uint8_t>(termination[8] & kCotNegative), 0);

  session->Stop();
  io->stop();
}
