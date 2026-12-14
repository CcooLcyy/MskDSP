#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>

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
  grpc::Status ListLinks(ModbusRTUProto::ListLinksResponse* out) const;
  grpc::Status StartLink(const std::string& connName);
  grpc::Status StopLink(const std::string& connName);
  grpc::Status DeleteLink(const std::string& connName);
  void TryAutoStartReadyLinks(std::string_view trigger);

  grpc::Status UpsertPointTable(const ModbusRTUProto::UpsertPointTableRequest& request);
  grpc::Status GetPointTable(const std::string& connName, ModbusRTUProto::PointTable* out) const;
  grpc::Status ExecuteCommand(const DataCenterProto::ExecuteCommandRequest& request,
                              DataCenterProto::ExecuteCommandResponse* response);

private:
  friend class ModbusRTULinkManagerTestPeer;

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
  };

  class LatestCommandQueue {
  public:
    bool Push(PendingWriteCommand command);
    bool WaitPop(std::stop_token stopToken, PendingWriteCommand* out);
    void Close(bool discardPending);
    uint64_t replacedCount() const;

  private:
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::deque<std::string> tagOrder_;
    std::unordered_map<std::string, PendingWriteCommand> pendingByTag_;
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

  struct PollSample {
    using Value = std::variant<bool, mskdsp::numeric::Decimal20>;
    Value value;
    int64_t tsMs = 0;
    uint32_t flags = 0;
    bool qualityChanged = true;
    std::optional<uint32_t> publishedFlags;
    std::optional<mskdsp::numeric::Decimal20> publishedNumeric;
  };
  using PollSamples = std::unordered_map<std::string, PollSample>;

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
    // 轮询线程写入，停止并等待线程退出后由手动停止路径更新。
    std::shared_ptr<PollSamples> pollSamples = std::make_shared<PollSamples>();
    std::jthread pollThread;
    std::shared_ptr<grpc::ClientContext> dcCommandContext;
    std::shared_ptr<LatestCommandQueue> dcCommandQueue;
    std::jthread dcCommandReadThread;
    std::jthread dcCommandWriteThread;
  };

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
  grpc::Status executeWriteCommand(const std::string& connName,
                                   const ModbusRTUProto::LinkConfig& config,
                                   const PointTable::Point& point,
                                   std::shared_ptr<Bus> bus,
                                   const DataCenterProto::PointUpdate& update);

  grpc::Status stopLink(const std::string& connName, bool markSamplesNotTopical,
                        std::unique_lock<std::mutex>& mutationLock);
  static DataCenterProto::PublishRequest makeSampleUpdate(uint32_t connId, const std::string& tag,
                                                         const PollSample& sample);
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
  // 变更锁保护名称预留和整表快照直至落盘。先取变更锁再取 mu_，等待线程退出时两者均释放。
  std::mutex pointTableMutationMu_;
  std::unordered_set<std::string> stoppingByName_;
  PanelIndicators panel_;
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
