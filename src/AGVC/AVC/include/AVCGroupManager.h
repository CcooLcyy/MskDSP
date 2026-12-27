#pragma once

#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AVC.pb.h"
#include "AVCGroupStore.h"
#include "AVCLocalVoltagePolicy.h"
#include "AVCNumeric.hpp"
#include "AgvcDataCenterClient.h"
#include "AgvcStrategy.h"

namespace AVC {

struct ControlOutput;

class GroupManager {
public:
  explicit GroupManager(std::string moduleName, std::filesystem::path configDbPath = std::filesystem::path("./conf/config.db"));

  void setDataCenterServerAddress(std::string address);
  void setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub);

  grpc::Status LoadPersistedConfig();
  grpc::Status UpsertGroup(const AVCProto::UpsertGroupRequest& request, AVCProto::GroupInfo* out);
  grpc::Status RenameGroup(const std::string& oldGroupName, const std::string& newGroupName, AVCProto::GroupInfo* out);
  grpc::Status GetGroup(const std::string& groupName, AVCProto::GroupInfo* out, bool summaryOnly = false) const;
  grpc::Status GetLocalVoltagePolicy(const std::string& groupName, AVCProto::LocalVoltagePolicyInfo* out) const;
  grpc::Status ApplyLocalVoltagePolicy(const AVCProto::ApplyLocalVoltagePolicyRequest& request, AVCProto::LocalVoltagePolicyInfo* out);
  grpc::Status ListGroups(AVCProto::ListGroupsResponse* out, bool summaryOnly = false) const;
  grpc::Status StartGroup(const std::string& groupName);
  grpc::Status StopGroup(const std::string& groupName);
  grpc::Status DeleteGroup(const std::string& groupName);
  grpc::Status ExecuteCommand(const DataCenterProto::ExecuteCommandRequest& request, DataCenterProto::ExecuteCommandResponse* response);
  void TryAutoStartReadyGroups(std::string_view trigger);

private:
  using Decimal = mskdsp::numeric::Decimal20;

  struct ControlTrigger {
    std::atomic<bool> pending{false};
    std::counting_semaphore<1024> signal{0};
  };

  struct MeasurementStamp {
    int64_t timestampMs{0};
    bool valid{false};
  };

  struct GroupRuntime {
    AVCProto::GroupConfig config;
    uint32_t connId{0};
    AVCProto::GroupState state{AVCProto::GROUP_STATE_STOPPED};
    std::string lastError;
    // 控制权限状态仅保存在当前运行时，重启/恢复时按安全默认值重新初始化。
    bool functionEnabled{true};
    bool remoteEnabled{true};
    std::shared_ptr<std::mutex> outputMutex{std::make_shared<std::mutex>()};
    uint64_t sourceRevision{0};
    int64_t remoteCommandCutoverMs{0};
    int64_t measurementStartMs{0};
    int64_t lastPowerWriteMs{0};
    std::chrono::steady_clock::time_point lastPowerWriteAt{};
    std::unordered_map<std::string, MeasurementStamp> measurementStamps;
    std::optional<LocalVoltagePolicy> localPolicy;
    LocalVoltageEvaluator localEvaluator;
    AVCProto::LocalVoltagePolicyInfo localStatus;

    std::shared_ptr<grpc::ClientContext> dcSubscribeContext;
    std::jthread dcSubscribeThread;
    std::jthread controlThread;
    std::shared_ptr<ControlTrigger> controlTrigger;

    bool voltageMode{false};
    std::string commandTag;
    std::string voltageMeasTag;
    std::unordered_multimap<std::string, size_t> memberIndexByQMeasTag;
    std::unordered_set<std::string> baseTags;
    std::vector<std::string> subscribeTags;

    bool hasVoltageMeasRaw{false};
    Decimal voltageMeasRaw;

    bool hasVoltageCmdRaw{false};
    Decimal voltageCmdRaw;

    bool hasQTotalCmdRaw{false};
    Decimal qTotalCmdRaw;
    uint64_t commandRevision{0};
    uint64_t directResolvedCommandRevision{0};
    bool hasDirectResolvedDesiredTotalQKvar{false};
    Decimal directResolvedDesiredTotalQKvar;

    std::unordered_map<std::string, Decimal> baseRawByTag;
    std::vector<bool> hasMemberQMeasRaw;
    std::vector<Decimal> memberQMeasRaw;

    bool hasLastDesiredTotalQKvar{false};
    Decimal lastDesiredTotalQKvar;

    std::vector<bool> hasLastMemberTargetQKvar;
    std::vector<Decimal> lastMemberTargetQKvar;

    std::shared_ptr<std::mutex> directionBlockPublishMutex{std::make_shared<std::mutex>()};
    std::vector<bool> hasPublishedMemberTargetQKvar;
    std::vector<Decimal> publishedMemberTargetQKvar;

    // 周期分配模式的命令节流状态。
    std::chrono::steady_clock::time_point lastCommandPublishedAt{};
    bool hasLastCommandPublishedAt{false};

    bool hasLastUnallocatedQKvar{false};
    Decimal lastUnallocatedQKvar;
  };

  grpc::Status validateGroupName(const std::string& groupName) const;
  grpc::Status validateGroupConfig(const AVCProto::GroupConfig& config) const;
  grpc::Status fillGroupInfoLocked(const GroupRuntime& group, AVCProto::GroupInfo* out, bool summaryOnly = false) const;
  grpc::Status checkStartPreconditionsLocked(const GroupRuntime& group) const;
  grpc::Status tryAutoStartGroup(const std::string& groupName, std::string_view trigger);
  AVCProto::GroupsConfig dumpGroupsConfigLocked() const;
  grpc::Status saveGroupsLocked();
  grpc::Status restoreGroupFromConfig(const AVCProto::GroupConfig& config, AVCProto::GroupState restoredState);
  std::shared_ptr<std::mutex> findOutputMutex(const std::string& groupName) const;
  static int64_t wallClockMillis();
  static void resetControlSourceLocked(GroupRuntime* group);
  static void fillLocalPolicyInfoLocked(const GroupRuntime& group, AVCProto::LocalVoltagePolicyInfo* out);
  void localControlTick(const std::string& groupName, const std::shared_ptr<ControlTrigger>& trigger);

  void startThreadsLocked(const std::string& groupName, GroupRuntime* group);
  void primeControlInputs(const std::string& groupName);
  void requestControlLocked(const std::string& groupName, GroupRuntime* group, std::string_view reason, std::string_view tag);
  void publishControlStatePoints(const std::string& groupName, std::string_view trigger);
  void publishDefaultLimitPoints(const std::string& groupName, std::string_view trigger);
  void publishDirectionBlockPoints(const std::string& groupName, std::string_view reason);
  bool publishMemberSetpoints(
      const std::string& groupName,
      const std::shared_ptr<ControlTrigger>& trigger,
      uint32_t connId,
      const AVCProto::GroupConfig& config,
      const ControlOutput& output,
      std::string_view reason,
      bool* allApplied = nullptr);
  void publishCommandEchoPoint(
      uint32_t connId,
      const AVCProto::SignalSpec& commandSignal,
      AVCProto::ValueMode commandMode,
      const DataCenterProto::PointUpdate& update);

  bool handleUpdateLocked(GroupRuntime* group, const DataCenterProto::PointUpdate& update);

  enum class ControlTickResult { Complete, CommandChanged };
  ControlTickResult controlTick(const std::string& groupName, const std::shared_ptr<ControlTrigger>& trigger);

  static bool pointValueToDecimal(const DataCenterProto::PointValue& value, Decimal* out);
  static std::unordered_set<std::string> collectAllTags(const AVCProto::GroupConfig& config);
  static void rebuildTagCache(GroupRuntime* group, bool preserveDirectionTargets = false);

  mutable std::mutex mu_;
  std::unordered_map<std::string, GroupRuntime> groupsByName_;
  AVCGroupStore groupStore_;
  AGVC::DataCenterClient dataCenter_;
  AGVC::WeightedStrategy weightedStrategy_;
};

}  // namespace AVC
