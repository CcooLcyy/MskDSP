#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>

#include "AgcWriteRegistry.h"
#include "MQTTManager.grpc.pb.h"
#include "ModbusRTU.pb.h"
#include "ModbusRTUBus.h"
#include "ModbusRTUDataCenterClient.h"
#include "ModbusRTULinkStore.h"
#include "ModbusRTUMqttClient.h"
#include "ModbusRTUMqttBus.h"
#include "ModbusRTUMqttStore.h"
#include "ModbusRTUPanel.h"
#include "ModbusRTUPointTable.h"
#include "ModbusRTUPointTableStore.h"
#include "ModbusRTUPowerRead.hpp"
#include "ModbusRTUSerialBus.h"
#include "mskdsp/CommunicationState.hpp"

namespace ModbusRTU {

class LinkManager {
public:
  explicit LinkManager(std::string moduleName,
                       std::filesystem::path configDbPath = std::filesystem::path("./conf/config.db"));
  ~LinkManager();

  // 模块退出时只广播停止信号，服务处理完在途调用后由析构统一回收。
  void RequestStop();
  // 在开放查询接口前标记恢复中，避免首次查询把尚未读取的配置当作空表。
  void PrepareLinkRestore();
  void LoadPersistedConfig();

  void setDataCenterServerAddress(std::string address);
  void setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub);
  void setMqttStub(std::shared_ptr<MQTTManagerProto::MQTTManagerService::StubInterface> stub);

  grpc::Status UpdateConfig(const ModbusRTUProto::UpdateConfigRequest& request,
                            ModbusRTUProto::UpdateConfigResponse* response);
  grpc::Status GetConfig(ModbusRTUProto::GetConfigResponse* response) const;

  grpc::Status UpsertLink(const ModbusRTUProto::UpsertLinkRequest& request, ModbusRTUProto::LinkInfo* out);
  grpc::Status RenameLink(const std::string& oldConnName, const std::string& newConnName, ModbusRTUProto::LinkInfo* out);
  grpc::Status GetLink(const std::string& connName, ModbusRTUProto::LinkInfo* out) const;
  grpc::Status ListLinks(ModbusRTUProto::ListLinksResponse* out, bool countOnly = false) const;
  grpc::Status StartLink(const std::string& connName);
  grpc::Status StopLink(const std::string& connName);
  grpc::Status DeleteLink(const std::string& connName);
  void TryAutoStartReadyLinks(std::string_view trigger);

  grpc::Status UpsertPointTable(const ModbusRTUProto::UpsertPointTableRequest& request, std::string* savedRevision = nullptr);
  grpc::Status GetPointTable(const std::string& connName, ModbusRTUProto::PointTable* out,
                             const ModbusRTUProto::PointPageQuery* page = nullptr) const;
  grpc::Status ExecuteCommand(const DataCenterProto::ExecuteCommandRequest& request,
                              DataCenterProto::ExecuteCommandResponse* response);

private:
  friend class ModbusRTULinkManagerTestPeer;

  // 调用方持有变更锁。返回 true 表示已发布恢复后的连接列表，可以尝试自动轮询。
  bool restorePersistedLinks();

  enum class LastErrorSource {
    kNone,
    kPolling,
    kCommand,
    kSubscription,
    kLifecycle,
  };

  struct SerialKey {
    std::string device;
    uint32_t baudRate = 0;
    uint32_t dataBits = 0;
    ModbusRTUProto::Parity parity = ModbusRTUProto::PARITY_UNSPECIFIED;
    ModbusRTUProto::StopBits stopBits = ModbusRTUProto::STOP_BITS_UNSPECIFIED;
    uint32_t readTimeoutMs = 0;

    bool operator==(const SerialKey& other) const {
      return device == other.device &&
          baudRate == other.baudRate &&
          dataBits == other.dataBits &&
          parity == other.parity &&
          stopBits == other.stopBits &&
          readTimeoutMs == other.readTimeoutMs;
    }
  };

  struct SerialKeyHash {
    size_t operator()(const SerialKey& key) const;
  };

  struct BusEntry {
    std::shared_ptr<Bus> bus;
    size_t refCount = 0;
  };

  struct CommandGate {
    std::mutex mu;
    std::condition_variable cv;
    bool accepting = false;
    size_t active = 0;

    void Close();
  };

  struct PendingWriteCommand {
    PointTable::Point point;
    DataCenterProto::PointUpdate update;
    std::optional<PowerRead> powerRead;
    // 仅同一来源的新绝对设点可以撤销尚未提交的事务。
    std::stop_source superseded{std::nostopstate};
    // 重试和回读必须让位于该连接的下一条命令，不能用此信号取消首次增量写。
    std::stop_source followUps{std::nostopstate};
    std::chrono::steady_clock::time_point received = std::chrono::steady_clock::now();
    // 只为写线程实际取出的设点登记任务，不能让排在普通写后面的设点反过来阻塞普通写。
    std::unique_ptr<AgcTask> task{};
  };

  class LatestCommandQueue {
  public:
    using TokenHistory = std::unordered_map<std::string, std::string>;
    explicit LatestCommandQueue(std::shared_ptr<TokenHistory> history = std::make_shared<TokenHistory>())
        : latestTokenByTag_(std::move(history)) {}

    bool Push(PendingWriteCommand command);
    bool WaitPop(std::stop_token stopToken, PendingWriteCommand* out, Bus* bus = nullptr);
    void Close(bool discardPending);
    std::stop_source CurrentFollowUps() const;
    uint64_t replacedCount() const;

  private:
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    struct ActiveAbsolute {
      uint32_t source;
      std::string sourceTag;
      std::string destinationTag;
      std::stop_source superseded;
      bool canReplace = true;
    };
    std::deque<PendingWriteCommand> pending_;
    std::optional<ActiveAbsolute> active_;
    std::stop_source followUps_{std::nostopstate};
    std::shared_ptr<TokenHistory> latestTokenByTag_;
    bool closed_{false};
    uint64_t replacedCount_{0};
  };

  struct MqttKey {
    std::string serialPort;
    uint32_t baudRate = 0;
    uint32_t dataBits = 0;
    ModbusRTUProto::Parity parity = ModbusRTUProto::PARITY_UNSPECIFIED;
    ModbusRTUProto::StopBits stopBits = ModbusRTUProto::STOP_BITS_UNSPECIFIED;
    uint32_t requestTimeoutMs = 0;
    uint32_t byteTimeoutMs = 0;
    uint32_t frameTimeoutMs = 0;
    uint32_t estSize = 0;

    bool operator==(const MqttKey& other) const {
      return serialPort == other.serialPort &&
          baudRate == other.baudRate &&
          dataBits == other.dataBits &&
          parity == other.parity &&
          stopBits == other.stopBits &&
          requestTimeoutMs == other.requestTimeoutMs &&
          byteTimeoutMs == other.byteTimeoutMs &&
          frameTimeoutMs == other.frameTimeoutMs &&
          estSize == other.estSize;
    }
  };

  struct MqttKeyHash {
    size_t operator()(const MqttKey& key) const;
  };

  struct PollOrder {
    uint64_t submitted = 0;
    uint64_t preceding = 0;

    // 未发帧时，只有取得总线后更新的样本才能取代这次失败。
    bool supersededBy(uint64_t current) const {
      return submitted ? current >= submitted : current > preceding;
    }
  };
  enum class SampleOrigin { Poll, ConfirmedWrite, UnconfirmedWrite };
  struct PollSample {
    using Value = std::variant<bool, mskdsp::numeric::Decimal20>;
    Value value;
    int64_t tsMs = 0;
    uint32_t flags = 0;
    bool qualityChanged = true;
    std::optional<uint32_t> publishedFlags;
    std::optional<mskdsp::numeric::Decimal20> publishedNumeric;
    uint64_t transactionOrder = 0;
  };
  struct FeedbackWindow {
    DataCenterProto::AgcPowerFeedback feedback;
    std::string writeTag;
    uint64_t writeOrder = 0;
    std::optional<std::chrono::steady_clock::time_point> acknowledgedAt;
    std::chrono::steady_clock::time_point expires;
    std::stop_token superseded;
    std::stop_source firstRead{std::nostopstate};
    std::stop_source followUps{std::nostopstate};
    std::optional<PowerReadTarget> readTarget;
    std::optional<mskdsp::numeric::Decimal20> lastReportedPower;
    unsigned remainingPolls = 3;
  };
  struct WriteAttempt {
    std::stop_token stopToken{};
    FeedbackWindow* window = nullptr;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    // 同步命令只撤销接收时已有的追加任务。参数校验失败时不打断正在进行的观察。
    std::stop_source previousFollowUps{std::nostopstate};
  };
  struct PollSamples {
    // 只在处理和发布已完成的采样时持有，等待总线期间必须释放。
    std::mutex mu;
    std::unordered_map<std::string, PollSample> values;
    std::unordered_map<std::string, FeedbackWindow> feedbackByTag;
    // 只记录用尽读机会仍未取得实测的连续轮数，普通读和优先读均可解除限制。
    std::unordered_map<std::string, unsigned> missedPowerRounds;
    // 线程开始之前填充，连接运行期间只更新各写点的原子序号。
    std::unordered_map<std::string, std::atomic<uint64_t>> writeOrders;

    std::atomic<uint64_t>* writeOrder(const std::string& tag) {
      auto it = writeOrders.find(tag);
      return it == writeOrders.end() ? nullptr : &it->second;
    }
  };

  struct LinkRuntime {
    ModbusRTUProto::LinkConfig config;
    SerialKey serialKey;
    MqttKey mqttKey;
    uint32_t connId = 0;
    uint64_t communicationGeneration = 0;
    uint32_t failedAcquisitionRounds = 0;
    // 每次启动后的首轮有效采样也检查上次运行是否遗留活动告警。
    bool acquisitionRecoveryPending = true;
    // 按连接串行发布，避免一个连接等待 DataCenter 时阻塞其他连接心跳。
    std::shared_ptr<std::mutex> communicationPublishMutex = std::make_shared<std::mutex>();
    ModbusRTUProto::LinkState state = ModbusRTUProto::LINK_STATE_STOPPED;
    ModbusRTUProto::CommunicationState communicationState =
        ModbusRTUProto::COMMUNICATION_STATE_UNSPECIFIED;
    std::string lastError;
    std::string pollingError;
    std::string commandError;
    std::string subscriptionError;
    std::string lifecycleError;
    uint64_t pollingErrorRevision = 0;
    PointTable pointTable;
    uint64_t pointTableRevision = 1;
    std::string templateBindingsJson;
    bool pointTableConfigured = false;
    std::shared_ptr<Bus> bus;
    std::shared_ptr<CommandGate> commandGate = std::make_shared<CommandGate>();
    // 轮询和写后回读共用最新值，停止路径在两个线程都退出后更新品质。
    std::shared_ptr<PollSamples> pollSamples = std::make_shared<PollSamples>();
    std::jthread pollThread;
    std::shared_ptr<grpc::ClientContext> dcCommandContext;
    // 同名连接仅在旧订阅完全退出后才能重新启用，历史标识随连接保留以过滤旧快照。
    std::shared_ptr<LatestCommandQueue::TokenHistory> agcTokenHistory = std::make_shared<LatestCommandQueue::TokenHistory>();
    std::shared_ptr<LatestCommandQueue> dcCommandQueue;
    std::jthread dcCommandReadThread;
    std::jthread dcCommandWriteThread;
  };

  static mskdsp::agc::WriteTable makeAgcWriteTable(const LinkRuntime& link);
  void updateAgcWriteTableLocked(const LinkRuntime& link);
  static grpc::Status validateConnName(const std::string& connName);
  static grpc::Status normalizeLinkConfig(const ModbusRTUProto::LinkConfig& config, ModbusRTUProto::LinkConfig* out);
  static SerialKey makeSerialKey(const ModbusRTUProto::SerialConfig& serial);
  static MqttKey makeMqttKey(const ModbusRTUProto::LinkConfig& config);

  grpc::Status fillLinkInfoLocked(const LinkRuntime& link, ModbusRTUProto::LinkInfo* out) const;
  void setCommunicationState(const std::string& connName, uint64_t generation,
                             mskdsp::communication::State state);
  void publishCommunicationState(uint32_t connId, mskdsp::communication::State state);
  ModbusRTUProto::LinksConfig dumpLinksConfigLocked() const;
  ModbusRTUProto::PointTablesConfig dumpPointTablesConfigLocked() const;
  grpc::Status saveLinksConfig(const ModbusRTUProto::LinksConfig& config);
  grpc::Status savePointTablesConfig(const ModbusRTUProto::PointTablesConfig& config);
  bool isLinkAutoStartReadyLocked(const LinkRuntime& link, std::string* reason) const;
  grpc::Status maybeAutoStartLink(const std::string& connName, std::string_view trigger);
  void autoStartEligibleLinks(std::string_view trigger);
  grpc::Status ensureSerialCompatibleLocked(const SerialKey& key, const std::string& connName) const;
  grpc::Status ensureMqttCompatibleLocked(const MqttKey& key, const std::string& connName) const;
  std::shared_ptr<Bus> acquireSerialBusLocked(const SerialKey& key, const ModbusRTUProto::SerialConfig& serial);
  std::shared_ptr<Bus> releaseSerialBusLocked(const SerialKey& key);
  std::shared_ptr<Bus> acquireMqttBusLocked(const MqttKey& key, const ModbusRTUProto::LinkConfig& config,
                                           bool& reused);
  std::shared_ptr<Bus> releaseMqttBusLocked(const MqttKey& key);
  void startCommandSubscribeLocked(const std::string& connName, LinkRuntime* link);
  grpc::Status executeSubscribedWrite(const std::string& connName, const ModbusRTUProto::LinkConfig& config,
                                      const PendingWriteCommand& command, const std::shared_ptr<Bus>& bus,
                                      PollSamples& samples, FeedbackWindow& window);
  grpc::Status executeWriteCommand(const std::string& connName,
                                   const ModbusRTUProto::LinkConfig& config,
                                   const PointTable::Point& point,
                                   std::shared_ptr<Bus> bus,
                                   const DataCenterProto::PointUpdate& update,
                                   PollSamples& samples, const WriteAttempt& attempt);

  grpc::Status stopLink(const std::string& connName, bool markSamplesNotTopical,
                        std::unique_lock<std::mutex>& mutationLock);
  static DataCenterProto::PublishRequest makeSampleUpdate(uint32_t connId, const std::string& tag,
                                                         const PollSample& sample);
  bool publishSampleLocked(const std::string& connName, uint32_t connId, const std::string& tag,
                           PollSample& sample, const DataCenterProto::AgcPowerFeedback* feedback);
  bool acceptSample(const std::string& connName, uint32_t connId, PollSamples& samples,
                    const std::string& tag, PollSample::Value value, const mskdsp::numeric::Decimal20& deadband,
                     int64_t tsMs, uint64_t order, std::stop_token stopToken, SampleOrigin origin);
  void readPowerFeedback(const std::string& connName, const ModbusRTUProto::LinkConfig& config,
                         const PendingWriteCommand& command, Bus& bus,
                         PollSamples& samples, FeedbackWindow window, std::stop_token stopToken);
  void publishStoppedSamples(const std::string& connName, uint32_t connId, PollSamples& samples);

  void pollLoop(std::string connName,
                uint32_t connId, uint64_t communicationGeneration,
                ModbusRTUProto::LinkConfig config,
                PointTable pointTable,
                std::shared_ptr<Bus> bus, PollSamples& samples,
                std::stop_token stopToken);
  void updateLastError(const std::string& connName,
                       const std::string& error,
                       LastErrorSource source = LastErrorSource::kPolling);
  void clearLastError(const std::string& connName, LastErrorSource source);
  static void setLastErrorLocked(LinkRuntime* link,
                                 const std::string& error,
                                 LastErrorSource source);
  static void clearLastErrorLocked(LinkRuntime* link, LastErrorSource source);

  mutable std::mutex mu_;
  bool moduleStopping_ = false;
  // 与已发布的连接列表共用 mu_，进度缺席时列表才是最终结果。
  std::optional<ModbusRTUProto::LinkRestoreProgress> restoreProgress_;
  // 变更锁保护名称预留和整表快照直至落盘。先取变更锁再取 mu_，等待线程退出时两者均释放。
  std::mutex pointTableMutationMu_;
  std::unordered_set<std::string> stoppingByName_;
  PanelIndicators panel_;
  mskdsp::agc::WriteTableSource agcWriteTables_;
  std::unordered_map<std::string, LinkRuntime> linksByName_;
  std::unordered_map<SerialKey, BusEntry, SerialKeyHash> buses_;
  std::unordered_map<MqttKey, BusEntry, MqttKeyHash> mqttBuses_;
  std::unordered_set<std::string> pendingCreateByName_;
  DataCenterClient dataCenter_;
  MqttClient mqttClient_;
  ModbusRTUMqttStore mqttStore_;
  ModbusRTULinkStore linkStore_;
  ModbusRTUPointTableStore pointTableStore_;
};

}  // namespace ModbusRTU
