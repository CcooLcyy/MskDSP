#pragma once

#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AGC.pb.h"
#include "AGCAutoAllocation.hpp"
#include "AGCControl.h"
#include "AGCControlProfileStore.h"
#include "AGCGroupStore.h"
#include "AGCPowerFeedback.hpp"
#include "AgvcDataCenterClient.h"
#include "AgvcStrategy.h"
#include "mskdsp/Decimal20.hpp"

namespace AGC {

class GroupManager {
public:
  explicit GroupManager(std::string moduleName, std::filesystem::path configDbPath = std::filesystem::path("./conf/config.db"));
  ~GroupManager();

  void setDataCenterServerAddress(std::string address);
  void setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub);

  grpc::Status LoadPersistedConfig();
  grpc::Status UpsertGroup(const AGCProto::UpsertGroupRequest &request, AGCProto::GroupInfo *out);
  grpc::Status GetGroup(const std::string &groupName, AGCProto::GroupInfo *out) const;
  grpc::Status ListGroups(AGCProto::ListGroupsResponse *out, bool summaryOnly = false) const;
  grpc::Status StartGroup(const std::string &groupName);
  grpc::Status StopGroup(const std::string &groupName);
  grpc::Status DeleteGroup(const std::string &groupName);
  grpc::Status ExecuteCommand(const DataCenterProto::ExecuteCommandRequest &request, DataCenterProto::ExecuteCommandResponse *response);
  grpc::Status StartTuning(const AGCProto::StartTuningRequest &request, AGCProto::TuningStatus *out);
  grpc::Status StopTuning(const std::string &groupName, AGCProto::TuningStatus *out);
  grpc::Status GetTuningStatus(const std::string &groupName, AGCProto::TuningStatus *out) const;
  grpc::Status GetControlProfile(const std::string &groupName, AGCProto::GroupControlProfile *out) const;
  grpc::Status ConfirmControlProfile(const AGCProto::GroupControlProfile &profile, AGCProto::GroupControlProfile *out);
  void TryAutoStartReadyGroups(std::string_view trigger);

private:
  friend struct GroupManagerTestAccess;

  using Decimal = mskdsp::numeric::Decimal20;

  struct ControlTrigger {
    std::atomic<bool> pending{false};
    std::atomic<bool> feedbackPending{false};
    std::counting_semaphore<1024> signal{0};
  };

  struct GroupRuntime {
    AGCProto::GroupConfig config;
    uint32_t connId{0};
    AGCProto::GroupState state{AGCProto::GROUP_STATE_STOPPED};
    std::string lastError;
    // 控制权限状态仅保存在当前运行时，重启/恢复时按安全默认值重新初始化。
    bool functionEnabled{true};
    bool remoteEnabled{true};

    std::shared_ptr<grpc::ClientContext> dcSubscribeContext;
    std::jthread dcSubscribeThread;
    std::jthread controlThread;
    std::jthread tuningThread;
    std::shared_ptr<ControlTrigger> controlTrigger;
    std::shared_ptr<std::mutex> outputMutex = std::make_shared<std::mutex>();
    // 限值和闭锁共用一份快照，串行发布以避免旧快照覆盖新目标。
    std::shared_ptr<std::mutex> limitPublishMutex = std::make_shared<std::mutex>();
    std::optional<Decimal> acceptedTotalKw;
    bool limitsDirty{false};
    uint64_t controlRevision{0};

    // 由配置派生的缓存 tags（供订阅线程使用）。
    std::string cmdTag;
    // 按成员索引缓存的只读输出，不加入控制组订阅。
    std::vector<std::string> memberCommandEchoTags;
    std::unordered_map<std::string, std::vector<size_t>> memberIndexesByMeasTag;
    std::unordered_map<std::string, std::vector<size_t>> memberIndexesByCommunicationTag;
    struct MemberMaintenanceRuntime {
      std::optional<bool> status;
      int64_t sourceTsMs{0};
    };
    std::unordered_map<std::string, size_t> maintenanceInputByTag;
    std::vector<MemberMaintenanceRuntime> memberMaintenanceRuntime;
    struct DirectionInputBinding {
      size_t memberIndex;
      bool blocksIncrease;
    };
    struct MemberDirectionRuntime {
      MemberDirectionConstraint constraint;
      int64_t increaseSourceTsMs{0};
      int64_t decreaseSourceTsMs{0};
      int64_t measurementSourceTsMs{0};
    };
    std::unordered_map<std::string, DirectionInputBinding> directionInputByTag;
    std::vector<MemberDirectionRuntime> memberDirectionRuntime;
    bool memberControlInputsPrimed{false};
    std::vector<bool> memberAvailable;
    std::vector<bool> memberCommunicationHealthy;
    std::vector<int64_t> memberCommunicationSourceTs;
    std::vector<std::chrono::steady_clock::time_point> memberCommunicationReceivedAt;
    std::unordered_set<std::string> baseTags;
    std::vector<std::string> subscribeTags;

    bool hasCmdRaw{false};
    Decimal cmdRaw;
    uint64_t commandRevision{0};
    std::optional<std::vector<Decimal>> periodicReductionBaselineKw;
    uint64_t directResolvedCommandRevision{0};
    bool hasDirectResolvedDesiredTotalKw{false};
    Decimal directResolvedDesiredTotalKw;
    std::unordered_map<std::string, Decimal> baseRawByTag;
    std::vector<bool> hasMemberMeasRaw;
    std::vector<Decimal> memberMeasRaw;
    struct MeasurementValidity {
      int64_t sourceTsMs{0};
      uint64_t routeRevision{0};
      uint32_t sourceConnId{0};
      std::string sourceTag;
      std::chrono::steady_clock::time_point validUntil{};
      bool good{false};
    };
    std::vector<MeasurementValidity> memberMeasurementValidity;
    PowerFeedbackRound powerFeedback;
    // 只在成功发出整步余量后轮换同权成员，不改变常规设点分配。
    size_t nextPowerAllocationIndex{0};
    WriteStepCursor stepCursor;

    bool hasLastDesiredTotalKw{false};
    Decimal lastDesiredTotalKw;

    std::vector<bool> hasLastMemberTargetKw;
    std::vector<Decimal> lastMemberTargetKw;
    std::vector<bool> hasLastPublishedMemberSetpoint;
    std::vector<Decimal> lastPublishedMemberSetpointKw;
    // 独立于发布去重缓存：只保存成功下发的绝对目标，停止/功能投退时保留。
    std::vector<bool> hasPublishedMemberTargetKw;
    std::vector<Decimal> publishedMemberTargetKw;
    std::vector<std::chrono::steady_clock::time_point> lastMemberSetpointPublishedAt;
    bool hasLastCommandPublishedAt{false};
    std::chrono::steady_clock::time_point lastCommandPublishedAt{};
    std::vector<bool> hasLastControlMemberMeasKw;
    std::vector<Decimal> lastControlMemberMeasKw;

    AGCProto::GroupControlProfile controlProfile;
    std::vector<Decimal> integralMemoryKw;
    std::chrono::steady_clock::time_point lastControlTickAt{};
    AGCProto::TuningConfig tuningConfig;
    AGCProto::TuningStatus tuningStatus;
    std::chrono::steady_clock::time_point tuningPhaseStartedAt{};
    std::chrono::steady_clock::time_point tuningTaskStartedAt{};
    std::chrono::steady_clock::time_point tuningEnteredRangeAt{};
    std::vector<Decimal> tuningPhaseInitialMeasKw;
    Decimal tuningPreviousTargetKw;
    bool tuningInitialCaptured{false};
    bool tuningInRange{false};

    bool hasLastUnallocatedKw{false};
    Decimal lastUnallocatedKw;
  };

  grpc::Status validateGroupName(const std::string &groupName) const;
  grpc::Status validateGroupConfig(const AGCProto::GroupConfig &config) const;
  grpc::Status fillGroupInfoLocked(const GroupRuntime &g, AGCProto::GroupInfo *out, bool summaryOnly = false) const;
  grpc::Status checkStartPreconditionsLocked(const GroupRuntime &g) const;
  grpc::Status tryAutoStartGroup(const std::string &groupName, std::string_view trigger);
  AGCProto::GroupsConfig dumpGroupsConfigLocked() const;
  grpc::Status saveGroupsLocked();
  grpc::Status restoreGroupFromConfig(const AGCProto::GroupConfig &config, AGCProto::GroupState restoredState);
  grpc::Status validateTuningConfig(const AGCProto::TuningConfig &config) const;
  AGCProto::GroupControlProfile makeDefaultControlProfileLocked(const GroupRuntime &g) const;
  grpc::Status fillTuningStatusLocked(const GroupRuntime &g, AGCProto::TuningStatus *out) const;
  grpc::Status saveControlProfilesLocked();

  void startThreadsLocked(const std::string &groupName, GroupRuntime *g);
  void requestControlLocked(const std::string &groupName, GroupRuntime *g, std::string_view reason, std::string_view tag);
  void publishControlStatePoints(const std::string &groupName, std::string_view trigger);
  enum class LimitPointScope { All, Dynamic };
  void publishDefaultLimitPoints(const std::string &groupName, std::string_view trigger, LimitPointScope scope = LimitPointScope::All);
  void publishDirectionBlockPoints(const std::string &groupName, uint32_t connId, std::string_view trigger,
                                   const DirectionBlockOutput &output);
  void publishCommandEchoPoint(uint32_t connId, const AGCProto::ValueSpec &commandSpec, const DataCenterProto::PointUpdate &update);
  bool publishMemberSetpoints(const std::string &groupName,
                              uint32_t connId,
                              const AGCProto::GroupConfig &config,
                              const ControlOutput &output,
                              DataCenterProto::Quality quality,
                              uint64_t expectedRevision,
                              std::string_view trigger,
                              bool *publishedAny = nullptr,
                              bool feedbackAdjustment = false);

  bool handleUpdateLocked(GroupRuntime *g, const DataCenterProto::PointUpdate &update);
  bool primeMemberControlInputs(const std::string &groupName);
  static void copyMemberMeasurementsLocked(const GroupRuntime &g, ControlInput *input);
  static bool isMemberMaintenanceBlocked(const GroupRuntime &g, size_t index);
  static void copyMemberMaintenanceInputsLocked(const GroupRuntime &g, ControlInput *input);
  bool handleMemberMaintenanceInputLocked(GroupRuntime *g, size_t index, const DataCenterProto::PointUpdate &update);
  static void copyMemberDirectionInputsLocked(const GroupRuntime &g, ControlInput *input);
  static bool handleMemberDirectionInputLocked(GroupRuntime *g, const DataCenterProto::PointUpdate &update);
  static bool handleMemberDirectionMeasurementLocked(
      GroupRuntime *g, size_t index, const DataCenterProto::PointUpdate &update);
  bool refreshMemberAvailabilityLocked(GroupRuntime *g);
  void invalidateMemberParticipationLocked(GroupRuntime *g, const char *tuningError);
  void checkMemberAvailabilityTimeouts(const std::string &groupName);
  static void expirePowerFeedbackLocked(GroupRuntime *group);
  bool handlePowerFeedbackTick(const std::string &groupName, bool telemetryOnly);
  void controlTick(const std::string &groupName, bool *retryMemberControlSnapshot = nullptr,
                   bool telemetryOnly = false);

  static bool pointValueToDecimal(const DataCenterProto::PointValue &v, Decimal *out);

  static std::unordered_set<std::string> collectConfiguredTags(const AGCProto::GroupConfig &config);
  static std::unordered_set<std::string> collectAllTags(const AGCProto::GroupConfig &config);
  static void rebuildTagCache(GroupRuntime *g, bool resetPublishedTargets = true);

  mutable std::mutex mu_;
  std::unordered_map<std::string, GroupRuntime> groupsByName_;
  AGCGroupStore groupStore_;
  AGCControlProfileStore controlProfileStore_;
  std::unordered_map<std::string, AGCProto::GroupControlProfile> controlProfilesByGroup_;

  AGVC::DataCenterClient dataCenter_;
  AGVC::WeightedStrategy weightedStrategy_;
};

}  // namespace AGC
