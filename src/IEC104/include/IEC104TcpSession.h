#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/system/error_code.hpp>

#include "IEC104CommunicationMode.hpp"
#include "IEC104T1Recovery.hpp"
#include "IEC104TcpLink.h"

namespace IEC104 {

struct MatchIEC104 {
  template <typename Iterator>
  std::pair<Iterator, bool> operator()(Iterator begin, Iterator end) const {
    auto available = std::distance(begin, end);
    if (available < 2) {
      return {begin, false};
    }
    auto cur = begin;
    while (cur != end && static_cast<uint8_t>(*cur) != 0x68) {
      ++cur;
    }
    if (cur == end) {
      return {begin, false};
    }
    if (std::distance(cur, end) < 2) {
      return {begin, false};
    }
    auto apduLen = static_cast<uint8_t>(*(cur + 1));
    if (static_cast<int>(apduLen) + 2 > std::distance(cur, end)) {
      return {begin, false};
    }
    return {cur + apduLen + 2, true};
  }
};

class TcpSession : public std::enable_shared_from_this<TcpSession> {
public:
  using PointValueCallback = TcpLink::PointValueCallback;
  using SnapshotProvider = TcpLink::SnapshotProvider;
  using SoeReplayProvider = TcpLink::SoeReplayProvider;
  using SoeAcknowledgedCallback = TcpLink::SoeAcknowledgedCallback;
  using TimeSyncCallback = TcpLink::TimeSyncCallback;
  using CommandCallback = TcpLink::CommandCallback;
  using CommandExecutionModeCallback = TcpLink::CommandExecutionModeCallback;
  using ConnectionStateCallback = std::function<void(IEC104Proto::ConnectionState)>;
  using DataTransferCallback = std::function<void(bool)>;

  TcpSession(boost::asio::io_context& io, IEC104Proto::LinkConfig config, bool isClient,
             std::shared_ptr<FrameCapture> frameCapture = {},
             std::shared_ptr<CommunicationModeState> modes = {});
  ~TcpSession();

  void Start(boost::asio::ip::tcp::socket socket);
  void Stop();

  void SendPointValue(const PointValue& value, uint8_t cause);
  // 显式快照独立选择不带时标编码，普通点值和 SOE 仍沿用各自规则。
  bool SendPointValuesWithoutTime(std::vector<PointValue> values, uint8_t cause, bool activeOnly = false);
  bool IsDataTransferActive() const { return dataTransferReady_.load(); }
  void SendSoe(const SoeEvent& event);
  void SendTimeSync(int64_t tsMs);
  void SendSingleCommand(uint32_t ioa, bool value, bool useSelect);
  void SendRemoteControl(uint32_t ioa,
                         IEC104Proto::RemoteControlType type,
                         uint8_t value,
                         IEC104Proto::CommandExecutionMode mode);
  void SendSetpointCommand(uint32_t ioa, double value);

  void SetPointValueCallback(PointValueCallback cb);
  void SetInterrogationSnapshotProvider(SnapshotProvider provider);
  void SetActivationSnapshotProvider(SnapshotProvider provider);
  void SetSoeReplayProvider(SoeReplayProvider provider);
  void SetSoeAcknowledgedCallback(SoeAcknowledgedCallback cb);
  void SetTimeSyncCallback(TimeSyncCallback cb);
  void SetCommandCallback(CommandCallback cb);
  void SetCommandExecutionModeCallback(CommandExecutionModeCallback cb);
  void SetConnectionStateCallback(ConnectionStateCallback cb);
  void SetDataTransferCallback(DataTransferCallback cb);
  void SetClosedCallback(std::function<void()> cb);

private:
  friend class TcpLink;
  enum class FrameType { I, S, U };
  enum class UFrameType : uint8_t {
    STARTDT_ACT = 0x07,
    STARTDT_CON = 0x0B,
    STOPDT_ACT = 0x13,
    STOPDT_CON = 0x23,
    TESTFR_ACT = 0x43,
    TESTFR_CON = 0x83,
  };

  struct Apci {
    uint16_t k = 12;
    uint16_t w = 8;
    int t0 = 30;
    int t1 = 15;
    int t2 = 10;
    int t3 = 20;
  };

  boost::asio::io_context& io_;
  boost::asio::ip::tcp::socket socket_;
  boost::asio::streambuf buffer_;
  boost::asio::steady_timer t0Timer_;
  boost::asio::steady_timer t1Timer_;
  boost::asio::steady_timer t2Timer_;
  boost::asio::steady_timer t3Timer_;
  boost::asio::steady_timer pointFlushTimer_;
  // 已到期且进入执行队列的回调无法靠取消定时器撤回，使用代次隔离。
  uint64_t t1TimerGeneration_ = 0;
  uint64_t t3TimerGeneration_ = 0;
  T1Recovery t1Recovery_;

  IEC104Proto::LinkConfig config_;
  bool isClient_;
  Apci apci_;
  const std::shared_ptr<FrameCapture> frameCapture_;
  const std::shared_ptr<CommunicationModeState> modes_;
  // TCP 会话代次独立于 STARTDT/STOPDT，重新激活传输时保留实际模式。
  uint64_t modeGeneration_ = 0;
  uint16_t sendSeq_ = 0;
  uint16_t sendAckedSeq_ = 0;
  uint16_t recvSeqExpected_ = 0;
  size_t sendUnacked_ = 0;
  // 仅在本次数据传输中生效，累计确认推进前只允许忽略一次越界 S 帧。
  bool ignoredOutOfRangeSFrame_ = false;
  size_t recvSinceLastAck_ = 0;
  bool dataTransferActive_ = false;
  // 仅为跨线程查询与周期发送门控提供原子镜像，其余会话状态仍由 io_ 线程维护。
  std::atomic_bool dataTransferReady_{false};
  std::atomic_uint64_t dataTransferGeneration_{0};
  bool closing_ = false;
  bool ackPending_ = false;
  bool autoInterrogationSent_ = false;
  // 仅已写出的测试请求可以证明对方在最近一帧 I 帧之后仍有响应。
  enum class TestFrameState { Idle, Queued, Written };
  TestFrameState testFrame_ = TestFrameState::Idle;
  bool testCoversWindow_ = false;
  IEC104Proto::ConnectionState connectionState_ = IEC104Proto::CONNECTION_STATE_DISCONNECTED;

  std::deque<std::vector<uint8_t>> writeQueue_;
  enum class PointSource { Live, Snapshot, UntimedSnapshot };
  struct PendingAsdu {
    std::vector<uint8_t> bytes;
    std::optional<uint64_t> soeEventSequence;
    bool ordinaryTelemetry = false;
  };
  struct SentIFrame {
    std::optional<uint64_t> soeEventSequence;
    bool ordinaryTelemetry;
  };

  std::deque<PendingAsdu> pendingControlAsdu_;
  std::deque<PendingAsdu> pendingAsdu_;
  std::deque<SentIFrame> sentIFrames_;
  bool writing_ = false;

  PointValueCallback onPointValue_;
  SnapshotProvider interrogationSnapshotProvider_;
  SnapshotProvider activationSnapshotProvider_;
  SoeReplayProvider soeReplayProvider_;
  SoeAcknowledgedCallback onSoeAcknowledged_;
  TimeSyncCallback onTimeSync_;
  CommandCallback onCommand_;
  CommandExecutionModeCallback onCommandExecutionMode_;
  ConnectionStateCallback onConnectionState_;
  DataTransferCallback onDataTransfer_;
  std::function<void()> onClosed_;

  struct PendingPointValue {
    PointValue value;
    uint8_t cause = 0;
  };

  std::unordered_map<uint64_t, PendingPointValue> pointPendingByKey_;
  std::vector<PendingPointValue> pointPending_;
  std::chrono::milliseconds pointBatchWindow_{0};
  uint32_t pointMaxAsduBytes_ = 0;
  bool pointDedupe_ = true;
  bool pointFlushScheduled_ = false;
  bool soeReplayLoaded_ = false;
  std::unordered_set<uint64_t> soeSeenSequences_;
  std::deque<uint64_t> soeSeenSequenceOrder_;

  struct RemoteControlSelect {
    IEC104Proto::RemoteControlType type = IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE;
    uint8_t value = 0;
    std::chrono::steady_clock::time_point time;
  };
  std::unordered_map<uint32_t, RemoteControlSelect> remoteControlSelectByIoa_;
  std::unordered_map<uint32_t, RemoteControlSelect> outgoingRemoteControlByIoa_;
  std::unordered_map<uint32_t, std::shared_ptr<boost::asio::steady_timer>> outgoingRemoteControlTimersByIoa_;
  bool pointWithTime_ = false;

  void recordFrameDisconnect() const;
  void handleRead();
  void handleFrame(const std::vector<uint8_t>& apdu);
  void handleIFrame(const std::vector<uint8_t>& apdu);
  void handleSFrame(const std::vector<uint8_t>& apdu);
  void handleUFrame(const std::vector<uint8_t>& apdu);

  void processAsdu(const std::vector<uint8_t>& asdu);
  void handleMeasuredValue(const std::vector<uint8_t>& asdu, bool withTime);
  void handleSinglePoint(const std::vector<uint8_t>& asdu, bool withTime);
  void handleSingleCommand(const std::vector<uint8_t>& asdu);
  void handleDoubleCommand(const std::vector<uint8_t>& asdu);
  void handleRemoteControlCommand(const std::vector<uint8_t>& asdu,
                                  IEC104Proto::RemoteControlType type);
  void handleSetpointCommand(const std::vector<uint8_t>& asdu);
  void handleTimeSyncCommand(const std::vector<uint8_t>& asdu);
  void handleInterrogation(const std::vector<uint8_t>& asdu);

  void enqueueAsdu(std::vector<uint8_t> asdu,
                   std::optional<uint64_t> soeEventSequence = std::nullopt,
                   std::optional<bool> highPriority = std::nullopt,
                   bool ordinaryTelemetry = false);
  void enqueueSoe(const SoeEvent& event);
  void loadSoeReplay();
  void enqueuePointValue(const PointValue& value, uint8_t cause);
  void schedulePointFlush();
  void flushPoint(const boost::system::error_code& ec);
  void drainPointQueue();
  void clearPointQueue();
  void enqueuePointValuesBatch(std::vector<PointValue> values, uint8_t cause, PointSource source = PointSource::Snapshot);
  void trySendPending();
  void sendIFrame(const PendingAsdu &asdu);
  void sendSFrame();
  void sendUFrame(UFrameType type);
  void sendTestFrame();
  void enqueueWrite(std::vector<uint8_t> frame);
  void doWrite();

  std::vector<uint8_t> buildMeasuredValueAsdu(uint32_t ioa, double value, uint8_t quality, uint8_t cause, int64_t tsMs, bool withTime) const;
  std::vector<uint8_t> buildSinglePointAsdu(uint32_t ioa, bool value, uint8_t quality, uint8_t cause, int64_t tsMs, bool withTime) const;
  std::vector<uint8_t> buildMeasuredValueAsduSq0(const std::vector<PointValue>& values,
                                                  size_t start,
                                                  size_t count,
                                                  uint8_t cause,
                                                  bool withTime) const;
  std::vector<uint8_t> buildMeasuredValueAsduSq1(const std::vector<PointValue>& values,
                                                   size_t start,
                                                   size_t count,
                                                   uint8_t cause,
                                                   bool withTime) const;
  std::vector<uint8_t> buildSinglePointAsduSq0(const std::vector<PointValue>& values,
                                               size_t start,
                                               size_t count,
                                               uint8_t cause,
                                               bool withTime) const;
  std::vector<uint8_t> buildSinglePointAsduSq1(const std::vector<PointValue>& values,
                                               size_t start,
                                               size_t count,
                                               uint8_t cause,
                                               bool withTime) const;
  std::vector<uint8_t> buildInterrogationAsdu(uint8_t cause, uint8_t qoi) const;
  std::vector<uint8_t> buildTimeSyncAsdu(uint8_t cause, int64_t tsMs, bool positive = true) const;
  std::vector<uint8_t> buildSingleCommandAsdu(uint32_t ioa,
                                              bool value,
                                              bool select,
                                              uint8_t cause,
                                              bool positive) const;
  std::vector<uint8_t> buildRemoteControlAsdu(uint32_t ioa,
                                              IEC104Proto::RemoteControlType type,
                                              uint8_t value,
                                              bool select,
                                              uint8_t cause,
                                              bool positive) const;
  std::vector<uint8_t> buildSetpointCommandAsdu(uint32_t ioa,
                                                double value,
                                                bool select,
                                                uint8_t cause,
                                                bool positive) const;
  static bool encodeCp56Time2a(int64_t tsMs, std::array<uint8_t, 7>* out);
  static bool decodeCp56Time2a(const uint8_t* data, size_t size, int64_t* outMs);

  static FrameType frameType(const std::vector<uint8_t>& apdu);
  static Apci parseApci(const IEC104Proto::APCIParameters& in);

  void handleAck(uint16_t remoteAckSeq, bool canRestoreTolerance);
  void setDataTransferActive(bool active, const char* reason);
  bool isMasterStation() const;
  void sendAutoInterrogation(uint8_t qoi);
  void sendTimeSync(int64_t tsMs);
  void sendSingleCommand(uint32_t ioa, bool value, bool select);
  void sendRemoteControl(uint32_t ioa,
                         IEC104Proto::RemoteControlType type,
                         uint8_t value,
                         bool select);
  void cancelOutgoingRemoteControl(uint32_t ioa);
  void clearRemoteControlState();
  void sendSetpointCommand(uint32_t ioa, double value);
  void initPointBatchSettings();

  void startT0();
  void stopT0();
  void onT0Timeout(const boost::system::error_code& ec);

  void startT1();
  void armT1At(T1Recovery::Clock::time_point deadline);
  void stopT1();
  void onT1Timeout(const boost::system::error_code& ec);
  void finishT1Probe();
  void failT1Recovery(const char *reason);

  void startT2();
  void stopT2();
  void onT2Timeout(const boost::system::error_code& ec);

  void restartT3();
  void onT3Timeout(const boost::system::error_code& ec);
  void setConnectionState(IEC104Proto::ConnectionState state);
};

}  // namespace IEC104

namespace boost::asio {
template <>
struct is_match_condition<IEC104::MatchIEC104> : std::true_type {};
}  // namespace boost::asio
