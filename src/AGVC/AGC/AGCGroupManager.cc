#include "AGCGroupManager.h"

#include <grpcpp/client_context.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <expected>
#include <format>
#include <unordered_set>
#include <utility>

#include "AGCControl.h"
#include "AGCDefaultPoints.h"
#include "AGCGroupValidation.h"
#include "AGCLibInfo.h"
#include "AgcWriteRegistry.h"
#include "AgvcSetpointBinding.hpp"
#include "Logger.h"
#include "ThreadUtil.hpp"
#include "mskdsp/AgvcControlMode.hpp"
#include "mskdsp/Decimal20.hpp"

namespace AGC {
namespace {
grpc::Status makeNotFound(const std::string &groupName) {
  return grpc::Status(grpc::StatusCode::NOT_FOUND, std::format("未找到控制组: {}", groupName));
}

grpc::Status makeInvalid(std::string message) {
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::move(message));
}

grpc::Status makePreconditionFailed(std::string message) {
  return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::move(message));
}

const char *groupStateToString(AGCProto::GroupState state) {
  switch (state) {
  case AGCProto::GROUP_STATE_RUNNING:
    return "运行中";
  case AGCProto::GROUP_STATE_PENDING_DELETE:
    return "待删除";
  case AGCProto::GROUP_STATE_STOPPED:
    return "已停止";
  case AGCProto::GROUP_STATE_UNSPECIFIED:
  default:
    return "未指定";
  }
}

int64_t measurementNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string nextPowerRoundId(uint32_t connId) {
  // 轮次跨控制组实例、停启和同名重建递增，进程重启时更换前缀。
  static const auto instance = std::chrono::system_clock::now().time_since_epoch().count();
  static std::atomic<uint64_t> sequence{0};
  return std::format("{}-{}-{}", instance, connId, ++sequence);
}

AGCProto::ControlMode effectiveControlMode(const AGCProto::GroupConfig &config) {
  return config.control_mode() == AGCProto::CONTROL_MODE_UNSPECIFIED
             ? AGVC::kEventTriggered<AGCProto::ControlMode>
             : config.control_mode();
}

bool isPeriodicAllocationMode(const AGCProto::GroupConfig &config) {
  return effectiveControlMode(config) == AGVC::kPeriodicAllocation<AGCProto::ControlMode>;
}

bool sameValue(const Decimal &lhs, const Decimal &rhs) {
  return lhs == rhs;
}

std::expected<Decimal, numeric::DecimalError> engineeringValue(
    const AGCProto::SignalSpec &signal, const Decimal &value) {
  auto scale = numeric::Scale(signal);
  auto offset = numeric::Offset(signal);
  if (!scale.has_value() || !offset.has_value()) {
    return std::unexpected(!scale.has_value() ? scale.error() : offset.error());
  }
  return mskdsp::numeric::ApplyEngineering(value, *scale, *offset);
}

std::expected<Decimal, numeric::DecimalError> commandEchoEngineeringValue(
    const AGCProto::ValueSpec &spec, const Decimal &value) {
  auto scale = numeric::Scale(spec.signal());
  if (!scale.has_value()) {
    return std::unexpected(scale.error());
  }
  if (spec.mode() == AGCProto::VALUE_MODE_DELTA) {
    return value.Multiply(*scale);
  }
  return engineeringValue(spec.signal(), value);
}

std::string_view defaultPointTag(AGCProto::DefaultPointKind kind) {
  for (const auto &point : DefaultPointDefinitions()) {
    if (point.kind == kind) {
      return point.tag;
    }
  }
  return {};
}
}  // namespace

GroupManager::GroupManager(std::string moduleName, std::filesystem::path configDbPath) :
  groupStore_(configDbPath),
  controlProfileStore_(std::move(configDbPath)),
  dataCenter_(std::move(moduleName)) {}

GroupManager::~GroupManager() {
  std::vector<std::string> groupNames;
  {
    std::lock_guard<std::mutex> lock(mu_);
    groupNames.reserve(groupsByName_.size());
    for (const auto &[groupName, _] : groupsByName_) {
      groupNames.push_back(groupName);
    }
  }
  for (const auto &groupName : groupNames) {
    const auto status = StopGroup(groupName);
    if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
      LOG_WARNING("AGC 管理器析构时停止控制组失败: group_name={}, 原因={}", groupName, status.error_message());
    }
  }
}

void GroupManager::setDataCenterServerAddress(std::string address) {
  dataCenter_.setServerAddress(std::move(address));
}

void GroupManager::setDataCenterStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub) {
  dataCenter_.setStub(std::move(stub));
}

grpc::Status GroupManager::validateGroupName(const std::string &groupName) const {
  if (groupName.empty()) {
    return makeInvalid("group_name 不能为空");
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::validateGroupConfig(const AGCProto::GroupConfig &config) const {
  return AGC::ValidateGroupConfig(config);
}

grpc::Status GroupManager::fillGroupInfoLocked(const GroupRuntime &g, AGCProto::GroupInfo *out, bool summaryOnly) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  out->Clear();
  if (summaryOnly) {
    auto *config = out->mutable_config();
    config->set_group_name(g.config.group_name());
    config->set_control_mode(g.config.control_mode());
    if (g.config.has_p_cmd()) *config->mutable_p_cmd() = g.config.p_cmd();
    out->set_summary_member_count(g.config.members_size());
  } else {
    *out->mutable_config() = g.config;
  }
  // 只在返回副本补齐旧配置的默认值，保留原始持久化内容和调试配置快照。
  out->mutable_config()->set_setpoint_refresh_interval_seconds(g.config.setpoint_refresh_interval_seconds());
  out->set_supports_setpoint_refresh_interval(true);
  out->set_conn_id(g.connId);
  out->set_state(g.state);
  out->set_last_error(g.lastError);
  out->set_function_enabled(g.functionEnabled);
  out->set_remote_enabled(g.remoteEnabled);
  FillDefaultPointInfos(out->mutable_default_points());
  return grpc::Status::OK;
}

AGCProto::GroupControlProfile GroupManager::makeDefaultControlProfileLocked(const GroupRuntime &g) const {
  AGCProto::GroupControlProfile profile;
  profile.set_group_name(g.config.group_name());
  const auto persisted = controlProfilesByGroup_.find(g.config.group_name());
  for (const auto &member : g.config.members()) {
    if (!member.controllable()) {
      continue;
    }
    const AGCProto::MemberControlProfile *stored = nullptr;
    if (persisted != controlProfilesByGroup_.end()) {
      for (const auto &candidate : persisted->second.members()) {
        if (candidate.member_name() == member.member_name()) {
          stored = &candidate;
          break;
        }
      }
    }
    auto *target = profile.add_members();
    if (stored != nullptr) {
      *target = *stored;
    } else {
      target->set_member_name(member.member_name());
    }
  }
  if (persisted != controlProfilesByGroup_.end()) {
    profile.set_version(persisted->second.version());
    profile.set_confirmed_at_ms(persisted->second.confirmed_at_ms());
  }
  return profile;
}

grpc::Status GroupManager::fillTuningStatusLocked(const GroupRuntime &g, AGCProto::TuningStatus *out) const {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  *out = g.tuningStatus;
  out->set_group_name(g.config.group_name());
  if (out->state() == AGCProto::TUNING_STATE_RUNNING && out->started_at_ms() > 0) {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    out->set_elapsed_ms(now > static_cast<int64_t>(out->started_at_ms())
                            ? static_cast<uint64_t>(now) - out->started_at_ms()
                            : 0);
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::validateTuningConfig(const AGCProto::TuningConfig &config) const {
  auto lower = numeric::TuningLower(config);
  auto upper = numeric::TuningUpper(config);
  if (!lower.has_value() || !upper.has_value() || *lower >= *upper) {
    return makeInvalid("调试目标范围必须是有限数值且下限小于上限");
  }
  if (config.total_time_minutes() == 0 || config.attempt_max_time_minutes() == 0 ||
      config.target_entry_time_seconds() == 0 || config.stable_hold_time_seconds() == 0) {
    return makeInvalid("调试总时间、单轮时间、进入目标时间和稳定保持时间必须大于 0");
  }
  if (config.min_up_tests() < 3 || config.min_down_tests() < 3) {
    return makeInvalid("调试至少需要 3 次有效上调和 3 次有效下调");
  }
  auto tolerance = numeric::TuningTolerance(config);
  if (!tolerance.has_value() || *tolerance <= numeric::Zero()) {
    return makeInvalid("调试总量精度必须是大于 0 的有限数值");
  }
  const uint64_t requiredMinutes = static_cast<uint64_t>(config.min_up_tests()) + config.min_down_tests();
  if (static_cast<uint64_t>(config.total_time_minutes()) < requiredMinutes * config.attempt_max_time_minutes()) {
    return makeInvalid("调试总时间不足以覆盖配置的最低上调/下调次数和单轮最大时间");
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::saveControlProfilesLocked() {
  AGCProto::ControlProfilesConfig config;
  for (const auto &[_, profile] : controlProfilesByGroup_) {
    *config.add_profiles() = profile;
  }
  const auto status = controlProfileStore_.Save(config);
  if (!status.ok()) {
    LOG_ERROR("AGC 固定控制参数落盘失败: 原因={}", status.error_message());
  }
  return status;
}

grpc::Status GroupManager::checkStartPreconditionsLocked(const GroupRuntime &g) const {
  if (g.state == AGCProto::GROUP_STATE_PENDING_DELETE) {
    return makePreconditionFailed("控制组处于待删除状态");
  }
  auto status = validateGroupConfig(g.config);
  if (!status.ok()) {
    return makePreconditionFailed(std::format("控制组配置未通过当前校验: {}", status.error_message()));
  }
  if (g.connId == 0) {
    return makePreconditionFailed("控制组 conn_id 无效");
  }
  if (g.subscribeTags.empty()) {
    return makePreconditionFailed("控制组订阅标签为空，当前规则要求控制组配置完整后才启动控制组功能");
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::tryAutoStartGroup(const std::string &groupName, std::string_view trigger) {
  size_t memberCount = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    memberCount = static_cast<size_t>(it->second.config.members_size());
    if (it->second.state == AGCProto::GROUP_STATE_RUNNING) {
      LOG_INFO("AGC 自动启动控制组跳过: group_name={}, 触发来源={}, 原因=控制组已在运行", groupName, trigger);
      return grpc::Status::OK;
    }
    auto status = checkStartPreconditionsLocked(it->second);
    if (!status.ok()) {
      it->second.lastError = status.error_message();
      LOG_INFO("AGC 自动启动控制组跳过: group_name={}, 触发来源={}, 成员数={}, 原因={}", groupName, trigger, memberCount, status.error_message());
      return status;
    }
  }

  LOG_INFO("AGC 自动启动控制组: group_name={}, 触发来源={}, 规则=控制组配置通过当前校验且非待删除, 成员数={}", groupName, trigger, memberCount);
  auto status = StartGroup(groupName);
  if (!status.ok()) {
    LOG_WARNING("AGC 自动启动控制组失败: group_name={}, 触发来源={}, 原因={}", groupName, trigger, status.error_message());
  } else {
    LOG_INFO("AGC 自动启动控制组成功: group_name={}, 触发来源={}", groupName, trigger);
  }
  return status;
}

void GroupManager::TryAutoStartReadyGroups(std::string_view trigger) {
  std::vector<std::string> groupNames;
  {
    std::lock_guard<std::mutex> lock(mu_);
    groupNames.reserve(groupsByName_.size());
    for (const auto &[groupName, group] : groupsByName_) {
      if (group.state == AGCProto::GROUP_STATE_STOPPED) {
        groupNames.push_back(groupName);
      }
    }
  }

  if (groupNames.empty()) {
    LOG_INFO("AGC 自动启动检查完成: 触发来源={}, 当前无可评估控制组", trigger);
    return;
  }

  for (const auto &groupName : groupNames) {
    (void)tryAutoStartGroup(groupName, trigger);
  }
}

AGCProto::GroupsConfig GroupManager::dumpGroupsConfigLocked() const {
  AGCProto::GroupsConfig config;
  for (const auto &[_, group] : groupsByName_) {
    auto *persisted = config.add_persisted_groups();
    *persisted->mutable_config() = group.config;
    persisted->set_pending_delete(group.state == AGCProto::GROUP_STATE_PENDING_DELETE);
  }
  return config;
}

grpc::Status GroupManager::saveGroupsLocked() {
  auto config = dumpGroupsConfigLocked();
  auto status = groupStore_.Save(config);
  if (!status.ok()) {
    LOG_ERROR("AGC 控制组配置落盘失败: 原因={}", status.error_message());
  }
  return status;
}

grpc::Status GroupManager::restoreGroupFromConfig(const AGCProto::GroupConfig &config, AGCProto::GroupState restoredState) {
  auto status = validateGroupConfig(config);
  if (!status.ok()) {
    return status;
  }
  LOG_INFO("AGC 开始恢复控制组持久化记录: group_name={}, 状态={}, 成员数={}", config.group_name(), groupStateToString(restoredState), config.members_size());

  DataCenterProto::ConnectionInfo connInfo;
  status = dataCenter_.GetOrCreateConnection(config.group_name(), &connInfo);
  if (!status.ok()) {
    LOG_ERROR("AGC 恢复控制组时获取 DataCenter 连接失败: group_name={}, 成员数={}, 原因={}", config.group_name(), config.members_size(), status.error_message());
    return status;
  }
  if (connInfo.conn_id() == 0) {
    LOG_ERROR("AGC 恢复控制组时 DataCenter 返回无效 conn_id: group_name={}", config.group_name());
    return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回 conn_id=0");
  }

  GroupRuntime runtime;
  runtime.config = config;
  runtime.connId = connInfo.conn_id();
  runtime.state = restoredState;
  runtime.lastError.clear();
  runtime.functionEnabled = true;
  runtime.remoteEnabled = true;
  rebuildTagCache(&runtime);
  runtime.controlProfile = makeDefaultControlProfileLocked(runtime);
  runtime.integralMemoryKw.assign(static_cast<size_t>(config.members_size()), Decimal{});
  runtime.tuningStatus.set_group_name(config.group_name());
  runtime.tuningStatus.set_state(AGCProto::TUNING_STATE_IDLE);

  const auto tags = collectAllTags(config);
  if (!tags.empty()) {
    std::vector<std::string> tagList;
    tagList.reserve(tags.size());
    for (const auto &tag : tags) {
      tagList.emplace_back(tag);
    }
    auto connTagsStatus = dataCenter_.UpsertConnTags(runtime.connId, tagList, true);
    if (!connTagsStatus.ok()) {
      runtime.lastError = connTagsStatus.error_message();
      LOG_ERROR("AGC 恢复控制组时同步 DataCenter 连接标签注册表失败: group_name={}, conn_id={}, 标签数={}, 原因={}", config.group_name(), runtime.connId, tagList.size(), connTagsStatus.error_message());
    } else {
      LOG_INFO("AGC 恢复控制组时已同步 DataCenter 连接标签注册表: group_name={}, conn_id={}, 标签数={}", config.group_name(), runtime.connId, tagList.size());
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      groupsByName_[config.group_name()] = std::move(runtime);
    }
    publishControlStatePoints(config.group_name(), "控制组持久化恢复");
    publishDefaultLimitPoints(config.group_name(), "控制组持久化恢复");
    return connTagsStatus;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    groupsByName_[config.group_name()] = std::move(runtime);
  }
  publishControlStatePoints(config.group_name(), "控制组持久化恢复");
  publishDefaultLimitPoints(config.group_name(), "控制组持久化恢复");
  return grpc::Status::OK;
}

grpc::Status GroupManager::LoadPersistedConfig() {
  AGCProto::ControlProfilesConfig profiles;
  auto profileStatus = controlProfileStore_.Load(&profiles);
  if (!profileStatus.ok()) {
    LOG_ERROR("AGC 固定控制参数加载失败: 原因={}", profileStatus.error_message());
    return profileStatus;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    controlProfilesByGroup_.clear();
    for (const auto &profile : profiles.profiles()) {
      controlProfilesByGroup_[profile.group_name()] = profile;
    }
  }
  LOG_INFO("AGC 固定控制参数加载完成: 控制组数={}", profiles.profiles_size());

  AGCProto::GroupsConfig config;
  auto status = groupStore_.Load(&config);
  if (!status.ok()) {
    LOG_ERROR("AGC 控制组配置加载失败: 原因={}", status.error_message());
    return status;
  }
  LOG_INFO("AGC 控制组持久化配置载入摘要: persisted_groups={}, legacy_groups={}", config.persisted_groups_size(), config.groups_size());
  if (config.groups_size() == 0 && config.persisted_groups_size() == 0) {
    LOG_INFO("AGC 未发现本地控制组配置");
    return grpc::Status::OK;
  }

  size_t restored = 0;
  size_t failed = 0;
  if (config.persisted_groups_size() > 0) {
    for (const auto &persisted : config.persisted_groups()) {
      if (!persisted.has_config()) {
        ++failed;
        LOG_ERROR("AGC 恢复控制组失败: group_name=<空>, 原因=持久化记录缺少 config");
        continue;
      }
      const auto restoredState = persisted.pending_delete() ? AGCProto::GROUP_STATE_PENDING_DELETE
                                                            : AGCProto::GROUP_STATE_STOPPED;
      status = restoreGroupFromConfig(persisted.config(), restoredState);
      if (!status.ok()) {
        ++failed;
        LOG_ERROR("AGC 恢复控制组失败: group_name={}, 原因={}", persisted.config().group_name(), status.error_message());
        continue;
      }
      ++restored;
      LOG_INFO("AGC 已恢复控制组配置: group_name={}, 状态={}", persisted.config().group_name(), groupStateToString(restoredState));
    }
  } else {
    for (const auto &group : config.groups()) {
      status = restoreGroupFromConfig(group, AGCProto::GROUP_STATE_STOPPED);
      if (!status.ok()) {
        ++failed;
        LOG_ERROR("AGC 恢复控制组失败: group_name={}, 原因={}", group.group_name(), status.error_message());
        continue;
      }
      ++restored;
      LOG_INFO("AGC 已恢复控制组配置: group_name={}, 状态=已停止(兼容旧持久化格式)", group.group_name());
    }
  }

  LOG_INFO("AGC 控制组配置恢复完成: 成功={}, 失败={}", restored, failed);
  TryAutoStartReadyGroups("持久化恢复完成后");
  if (failed > 0) {
    return grpc::Status(grpc::StatusCode::INTERNAL, "部分控制组恢复失败");
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::UpsertGroup(const AGCProto::UpsertGroupRequest &request, AGCProto::GroupInfo *out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  auto status = validateGroupConfig(request.config());
  if (!status.ok()) {
    return status;
  }
  const auto groupName = request.config().group_name();

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it != groupsByName_.end()) {
      if (request.create_only()) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "group_name 已存在");
      }
      if (it->second.state == AGCProto::GROUP_STATE_RUNNING) {
        return makePreconditionFailed("更新配置前请先停止控制组");
      }
      if (it->second.state == AGCProto::GROUP_STATE_PENDING_DELETE) {
        return makePreconditionFailed("控制组处于待删除状态");
      }

      // 数据总线按标签名保留路由，旧写点若直接变成回显，可能继续向设备写入。
      const auto conflict = [](const auto &echoes, const AGCProto::GroupConfig &other) -> std::string {
        const auto configured = collectConfiguredTags(other);
        for (const auto &tag : echoes) {
          if (!tag.empty() && configured.contains(tag)) return tag;
        }
        return {};
      };
      auto reused = conflict(it->second.memberCommandEchoTags, request.config());
      if (reused.empty()) reused = conflict(MemberCommandEchoTags(request.config()), it->second.config);
      if (!reused.empty()) {
        LOG_WARNING("AGC 控制组更新存在回显与业务标签复用，组名={}，标签={}", groupName, reused);
        return makePreconditionFailed(std::format("标签「{}」不能直接在业务点和单机命令回显之间切换，请先移除原标签再配置", reused));
      }

      it->second.config = request.config();
      rebuildTagCache(&it->second);
      it->second.controlProfile = makeDefaultControlProfileLocked(it->second);
      it->second.integralMemoryKw.assign(static_cast<size_t>(request.config().members_size()), Decimal{});
      it->second.lastError.clear();
      fillGroupInfoLocked(it->second, out);
    } else {
      // create_only 在 DataCenter 已存在同名连接时应失败。
      if (request.create_only()) {
        bool exists = false;
        status = dataCenter_.ConnectionExists(groupName, &exists);
        if (!status.ok()) {
          return status;
        }
        if (exists) {
          return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "group_name 已存在");
        }
      }

      DataCenterProto::ConnectionInfo connInfo;
      status = dataCenter_.GetOrCreateConnection(groupName, &connInfo);
      if (!status.ok()) {
        return status;
      }
      if (connInfo.conn_id() == 0) {
        return grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 返回 conn_id=0");
      }

      auto [pos, inserted] = groupsByName_.try_emplace(groupName);
      auto &g = pos->second;
      g.config = request.config();
      g.connId = connInfo.conn_id();
      g.state = AGCProto::GROUP_STATE_STOPPED;
      g.lastError.clear();
      g.functionEnabled = true;
      g.remoteEnabled = true;
      rebuildTagCache(&g);
      g.controlProfile = makeDefaultControlProfileLocked(g);
      g.integralMemoryKw.assign(static_cast<size_t>(request.config().members_size()), Decimal{});
      g.tuningStatus.set_group_name(groupName);
      g.tuningStatus.set_state(AGCProto::TUNING_STATE_IDLE);
      fillGroupInfoLocked(g, out);
    }

    status = saveGroupsLocked();
    if (!status.ok()) {
      auto saveIt = groupsByName_.find(groupName);
      if (saveIt != groupsByName_.end()) {
        saveIt->second.lastError = status.error_message();
      }
      return status;
    }
  }

  // 尽力而为：将 tags 注册到 DataCenter 连接标签注册表（不回滚）。
  const auto tags = collectAllTags(request.config());
  if (!tags.empty()) {
    uint32_t connId = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it != groupsByName_.end()) {
        connId = it->second.connId;
      }
    }
    if (connId != 0) {
      std::vector<std::string> tagList;
      tagList.reserve(tags.size());
      for (const auto &t : tags) {
        tagList.emplace_back(t);
      }
      status = dataCenter_.UpsertConnTags(connId, tagList, true);
      if (!status.ok()) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = groupsByName_.find(groupName);
        if (it != groupsByName_.end()) {
          it->second.lastError = status.error_message();
        }
        return status;
      }
    }
  }
  publishControlStatePoints(groupName, "控制组配置更新成功");
  publishDefaultLimitPoints(groupName, "控制组配置更新成功");
  (void)tryAutoStartGroup(groupName, "控制组配置更新成功");
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    status = fillGroupInfoLocked(it->second, out);
    if (!status.ok()) {
      return status;
    }
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::GetGroup(const std::string &groupName, AGCProto::GroupInfo *out) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end()) {
    return makeNotFound(groupName);
  }
  return fillGroupInfoLocked(it->second, out);
}

grpc::Status GroupManager::ListGroups(AGCProto::ListGroupsResponse *out, bool summaryOnly) const {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  std::lock_guard<std::mutex> lock(mu_);
  out->Clear();
  for (const auto &[_, g] : groupsByName_) {
    auto *elem = out->add_groups();
    fillGroupInfoLocked(g, elem, summaryOnly);
  }
  return grpc::Status::OK;
}

void GroupManager::startThreadsLocked(const std::string &groupName, GroupRuntime *g) {
  if (g == nullptr) {
    return;
  }
  rebuildTagCache(g, false);

  const auto connId = g->connId;
  auto tags = g->subscribeTags;
  if (connId == 0 || tags.empty()) {
    LOG_WARNING("AGC 控制组启动控制功能失败: group_name={}, conn_id={}, 原因=订阅标签为空或连接无效", groupName, connId);
    return;
  }

  g->controlTrigger = std::make_shared<ControlTrigger>();
  auto trigger = g->controlTrigger;

  g->controlThread = ModuleManager::StartModuleThread(
      AGCLibInfo.LIB_NAME,
      [this, groupName, trigger](std::stop_token st) {
        std::stop_callback cb(st, [trigger]() { trigger->signal.release(); });

        bool periodicAllocation = false;
        double calculationPeriodSeconds = 1.0;
        {
          std::lock_guard<std::mutex> lock(mu_);
          auto it = groupsByName_.find(groupName);
          if (it != groupsByName_.end()) {
            periodicAllocation = isPeriodicAllocationMode(it->second.config);
            const auto configuredPeriod = it->second.config.calculation_execution_period_seconds();
            if (std::isfinite(configuredPeriod) && configuredPeriod > 0.0) {
              calculationPeriodSeconds = std::clamp(configuredPeriod, 1.0, 15.0);
            }
          }
        }

        if (!periodicAllocation) {
          std::chrono::steady_clock::time_point nextMemberControlSnapshotRetry;
          while (true) {
            (void)trigger->signal.try_acquire_for(std::chrono::milliseconds(250));
            if (st.stop_requested()) {
              break;
            }
            const bool retryScheduled = nextMemberControlSnapshotRetry.time_since_epoch().count() != 0;
            const bool ready = !retryScheduled || std::chrono::steady_clock::now() >= nextMemberControlSnapshotRetry;
            if (ready && (trigger->pending.exchange(false) || retryScheduled)) {
              bool retryMemberControlSnapshot = false;
              controlTick(groupName, &retryMemberControlSnapshot);
              nextMemberControlSnapshotRetry = retryMemberControlSnapshot
                                                   ? std::chrono::steady_clock::now() + std::chrono::seconds(1)
                                                   : std::chrono::steady_clock::time_point{};
            }
            // 正常计算已经发布限值。反馈跟踪、等待输入快照等路径提前返回时，在此补发。
            checkMemberAvailabilityTimeouts(groupName);
          }
          return;
        }

        // 等待本轮首条命令时仍须更新动态限值，控制组功能重新启动后可能保留上次接受的目标。
        while (!trigger->signal.try_acquire_for(std::chrono::milliseconds(250))) {
          if (st.stop_requested()) return;
          checkMemberAvailabilityTimeouts(groupName);
        }
        if (st.stop_requested()) {
          return;
        }
        trigger->pending.store(false);
        controlTick(groupName);

        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(calculationPeriodSeconds));
        auto nextTick = std::chrono::steady_clock::now() + period;
        while (!st.stop_requested()) {
          // 即使输入通知持续到达，也不能推迟已经到期的周期计算。
          if (std::chrono::steady_clock::now() >= nextTick) {
            controlTick(groupName);
            nextTick = std::chrono::steady_clock::now() + period;
            continue;
          }
          checkMemberAvailabilityTimeouts(groupName);
          const auto wakeAt = std::min(nextTick, std::chrono::steady_clock::now() + std::chrono::milliseconds(250));
          if (trigger->signal.try_acquire_until(wakeAt)) {
            trigger->pending.store(false);
            // 反馈唤醒只上送实测和偏差，不移动周期计算时刻或绕过命令限频。
            if (!st.stop_requested() && trigger->feedbackPending.exchange(false)) {
              controlTick(groupName, nullptr, true);
            }
            continue;
          }
          if (std::chrono::steady_clock::now() < nextTick) continue;
          controlTick(groupName);
          nextTick = std::chrono::steady_clock::now() + period;
        }
      });

  g->dcSubscribeContext = std::make_shared<grpc::ClientContext>();
  auto ctx = g->dcSubscribeContext;

  g->dcSubscribeThread = ModuleManager::StartModuleThread(
      AGCLibInfo.LIB_NAME,
      [this, groupName, ctx, connId, tags](std::stop_token st) {
        std::stop_callback cb(st, [&ctx]() { ctx->TryCancel(); });

        // 快照与实时输入由同一订阅依次交付，避免独立 GetLatest 与注册订阅之间漏失或回写旧值。
        LOG_INFO("AGC 开始建立带初始快照的 DataCenter 订阅: group_name={}, conn_id={}, 标签数={}",
                 groupName, connId, tags.size());
        auto reader = dataCenter_.Subscribe(ctx.get(), connId, tags, true);
        if (!reader) {
          LOG_ERROR("AGC 建立 DataCenter 订阅失败: group_name={}, conn_id={}, 标签数={}", groupName, connId, tags.size());
          return;
        }

        DataCenterProto::PointUpdate update;
        while (reader->Read(&update)) {
          std::shared_ptr<std::mutex> outputMutex;
          {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = groupsByName_.find(groupName);
            if (it == groupsByName_.end()) {
              break;
            }
            const auto measurement = it->second.memberIndexesByMeasTag.find(update.dst_tag());
            const auto &feedback = it->second.powerFeedback;
            // 关联回读必须等标识登记。首轮批量发布期间普通实测仍可更新缓存，
            // 影响限值、保护条件或整组校正的量测需要同输出串行。
            const bool affectsMemberControl = measurement != it->second.memberIndexesByMeasTag.end() &&
                (update.has_agc_feedback() ||
                 (feedback.Tracking(it->second.controlRevision) && feedback.CanAdjust()) ||
                 std::ranges::any_of(measurement->second, [&](size_t index) {
                   const auto &member = it->second.config.members(static_cast<int>(index));
                   return !member.controllable() || member.measurement_validity_ms() != 0 ||
                          member.has_increase_block_input() || member.has_decrease_block_input() || member.has_maintenance_status();
                 }));
            const bool affectsControlTarget =
                (!it->second.cmdTag.empty() && update.dst_tag() == it->second.cmdTag) ||
                it->second.baseTags.contains(update.dst_tag()) ||
                it->second.memberIndexesByCommunicationTag.contains(update.dst_tag()) ||
                it->second.maintenanceInputByTag.contains(update.dst_tag()) ||
                it->second.directionInputByTag.contains(update.dst_tag()) ||
                affectsMemberControl;
            if (affectsControlTarget) {
              outputMutex = it->second.outputMutex;
            }
          }
          std::unique_lock<std::mutex> outputLock;
          if (outputMutex) {
            outputLock = std::unique_lock<std::mutex>(*outputMutex);
          }

          bool publishCommandEcho = false;
          bool publishMeasurementOnly = false;
          uint32_t commandEchoConnId = 0;
          AGCProto::ValueSpec commandEchoSpec;
          {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = groupsByName_.find(groupName);
            if (it == groupsByName_.end() || it->second.dcSubscribeContext != ctx) {
              break;
            }
            if (!it->second.cmdTag.empty() && update.dst_tag() == it->second.cmdTag) {
              publishCommandEcho = true;
              commandEchoConnId = it->second.connId;
              commandEchoSpec = it->second.config.p_cmd();
            }
            auto &group = it->second;
            const auto revision = group.controlRevision;
            if (handleUpdateLocked(&group, update)) {
              const bool measurement = group.memberIndexesByMeasTag.contains(update.dst_tag());
              const bool tracking = group.powerFeedback.Tracking(group.controlRevision);
              if (measurement && update.has_agc_feedback() && !tracking && group.controlRevision == revision &&
                  group.tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING) {
                // 迟到的关联量测仍然是真实出力。只更新汇总，不因旧标识另启一轮。
                publishMeasurementOnly = true;
              } else if (group.controlTrigger && isPeriodicAllocationMode(group.config) && tracking && measurement) {
                if (!group.controlTrigger->feedbackPending.exchange(true)) {
                  group.controlTrigger->signal.release();
                }
              } else {
                requestControlLocked(groupName, &group, "订阅输入点更新", update.dst_tag());
              }
            }
          }
          if (publishMeasurementOnly) handlePowerFeedbackTick(groupName, true);
          if (publishCommandEcho && commandEchoConnId != 0) {
            publishCommandEchoPoint(commandEchoConnId, commandEchoSpec, update);
          }
        }

        auto finishStatus = reader->Finish();
        LOG_INFO("AGC DataCenter 订阅已结束: group_name={}, conn_id={}, 已请求停止={}, 状态码={}",
                 groupName, connId, st.stop_requested(), static_cast<int>(finishStatus.error_code()));
        if (!finishStatus.ok() && !st.stop_requested()) {
          std::lock_guard<std::mutex> lock(mu_);
          auto it = groupsByName_.find(groupName);
          if (it != groupsByName_.end()) {
            it->second.lastError = finishStatus.error_message();
          }
        }
      });
  LOG_INFO("AGC 控制组已启用控制功能: group_name={}, conn_id={}, 订阅标签数={}, 控制方式={}",
           groupName,
           connId,
           tags.size(),
           isPeriodicAllocationMode(g->config) ? "周期分配" : "事件触发");
}

grpc::Status GroupManager::StartGroup(const std::string &groupName) {
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }

  bool alreadyRunning = false;
  AGCProto::ControlMode controlMode = AGVC::kEventTriggered<AGCProto::ControlMode>;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    controlMode = effectiveControlMode(it->second.config);
    if (it->second.state == AGCProto::GROUP_STATE_RUNNING) {
      alreadyRunning = true;
    } else {
      status = checkStartPreconditionsLocked(it->second);
      if (!status.ok()) {
        it->second.lastError = status.error_message();
        return status;
      }
      startThreadsLocked(groupName, &it->second);
      it->second.state = AGCProto::GROUP_STATE_RUNNING;
      it->second.lastError.clear();
    }
  }
  if (alreadyRunning) {
    publishControlStatePoints(groupName, "控制组启动幂等请求");
    publishDefaultLimitPoints(groupName, "控制组启动幂等请求", LimitPointScope::Dynamic);
    LOG_INFO("AGC 启动控制组请求幂等成功: group_name={}, 原因=控制组已在运行", groupName);
    return grpc::Status::OK;
  }
  publishControlStatePoints(groupName, "控制组启动");
  publishDefaultLimitPoints(groupName, "控制组启动", LimitPointScope::Dynamic);
  LOG_INFO("AGC 控制组已启动控制功能: group_name={}, 控制方式={}",
           groupName,
           controlMode == AGVC::kPeriodicAllocation<AGCProto::ControlMode> ? "周期分配" : "事件触发");
  return grpc::Status::OK;
}

grpc::Status GroupManager::StopGroup(const std::string &groupName) {
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }

  std::jthread dcSubscribeThread;
  std::jthread controlThread;
  std::jthread tuningThread;
  std::shared_ptr<ControlTrigger> controlTrigger;
  std::shared_ptr<std::mutex> outputMutex;
  bool pendingDelete = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    outputMutex = it->second.outputMutex;
  }
  std::unique_lock<std::mutex> outputLock;
  if (outputMutex) {
    outputLock = std::unique_lock<std::mutex>(*outputMutex);
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    dcSubscribeThread = std::move(it->second.dcSubscribeThread);
    controlThread = std::move(it->second.controlThread);
    tuningThread = std::move(it->second.tuningThread);
    controlTrigger = std::move(it->second.controlTrigger);
    it->second.dcSubscribeContext.reset();
    pendingDelete = (it->second.state == AGCProto::GROUP_STATE_PENDING_DELETE);
    it->second.state = pendingDelete ? AGCProto::GROUP_STATE_PENDING_DELETE : AGCProto::GROUP_STATE_STOPPED;
    ++it->second.controlRevision;
    it->second.powerFeedback = {};
    it->second.stepCursor = {};
    std::fill(it->second.hasLastPublishedMemberSetpoint.begin(),
              it->second.hasLastPublishedMemberSetpoint.end(),
              false);
    std::fill(it->second.lastMemberSetpointPublishedAt.begin(),
              it->second.lastMemberSetpointPublishedAt.end(),
              std::chrono::steady_clock::time_point{});
    std::fill(it->second.integralMemoryKw.begin(), it->second.integralMemoryKw.end(), Decimal{});
    it->second.commandRevision = 0;
    it->second.periodicReductionBaselineKw.reset();
    it->second.directResolvedCommandRevision = 0;
    it->second.hasDirectResolvedDesiredTotalKw = false;
    it->second.directResolvedDesiredTotalKw = Decimal{};
    it->second.hasLastCommandPublishedAt = false;
    it->second.lastCommandPublishedAt = std::chrono::steady_clock::time_point{};
    if (it->second.tuningStatus.state() == AGCProto::TUNING_STATE_RUNNING) {
      it->second.tuningStatus.set_state(AGCProto::TUNING_STATE_STOPPED);
      it->second.tuningStatus.set_last_error("控制组停止导致自动调试中止");
    }
  }
  if (outputLock.owns_lock()) {
    outputLock.unlock();
  }
  if (dcSubscribeThread.joinable()) {
    dcSubscribeThread.request_stop();
  }
  if (controlThread.joinable()) {
    controlThread.request_stop();
  }
  if (controlTrigger) {
    controlTrigger->signal.release();
  }
  if (dcSubscribeThread.joinable()) {
    dcSubscribeThread.join();
  }
  if (controlThread.joinable()) {
    controlThread.join();
  }
  if (tuningThread.joinable()) {
    tuningThread.request_stop();
    tuningThread.join();
  }
  if (pendingDelete) {
    LOG_INFO("AGC 控制组已停止并保持待删除状态: group_name={}", groupName);
  } else {
    LOG_INFO("AGC 控制组已停止: group_name={}", groupName);
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::DeleteGroup(const std::string &groupName) {
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }

  status = StopGroup(groupName);
  if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
    return status;
  }

  auto dc = dataCenter_.DeleteConnection(groupName);
  if (!dc.ok() && dc.error_code() != grpc::StatusCode::NOT_FOUND) {
    AGCProto::GroupsConfig groupsConfig;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it != groupsByName_.end()) {
        it->second.state = AGCProto::GROUP_STATE_PENDING_DELETE;
        it->second.lastError = dc.error_message();
        groupsConfig = dumpGroupsConfigLocked();
      }
    }
    if (groupsConfig.persisted_groups_size() > 0) {
      auto saveStatus = groupStore_.Save(groupsConfig);
      if (!saveStatus.ok()) {
        LOG_ERROR("AGC 待删除控制组配置落盘失败: group_name={}, 原因={}", groupName, saveStatus.error_message());
        return saveStatus;
      }
    }
    LOG_WARNING("AGC 删除控制组失败，已标记待删除: group_name={}, 原因={}", groupName, dc.error_message());
    return dc;
  }

  std::lock_guard<std::mutex> lock(mu_);
  groupsByName_.erase(groupName);
  status = saveGroupsLocked();
  if (!status.ok()) {
    return status;
  }
  controlProfilesByGroup_.erase(groupName);
  status = saveControlProfilesLocked();
  if (!status.ok()) {
    LOG_WARNING("AGC 控制组已删除，但清理固定控制参数失败: group_name={}, 原因={}", groupName, status.error_message());
  }
  return grpc::Status::OK;
}

grpc::Status GroupManager::ExecuteCommand(
    const DataCenterProto::ExecuteCommandRequest &request,
    DataCenterProto::ExecuteCommandResponse *response) {
  if (response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response 为空");
  }
  response->Clear();
  if (!request.has_dst()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "dst 不能为空");
  }
  if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }
  *response->mutable_dst() = request.dst();

  const auto groupName = request.dst().conn_name();
  const auto functionTag = defaultPointTag(AGCProto::DEFAULT_POINT_KIND_FUNCTION_ENABLE);
  const auto remoteTag = defaultPointTag(AGCProto::DEFAULT_POINT_KIND_REMOTE_OPERATION);
  const bool isFunctionPoint = request.dst().tag() == functionTag;
  const bool isRemotePoint = request.dst().tag() == remoteTag;
  if (isFunctionPoint || isRemotePoint) {
    if (request.has_agvc_setpoint_spec()) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
      response->set_reason("上位机调节指令不能修改 AGC 功能或远方状态");
      LOG_WARNING("AGC 拒绝向控制状态点调节: group_name={}, tag={}, request_id={}", groupName, request.dst().tag(), request.request_id());
      return grpc::Status::OK;
    }
    std::shared_ptr<std::mutex> outputMutex;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it != groupsByName_.end()) {
        outputMutex = it->second.outputMutex;
      }
    }
    std::unique_lock<std::mutex> outputLock;
    if (outputMutex) {
      outputLock = std::unique_lock<std::mutex>(*outputMutex);
    }

    bool publishState = false;
    bool requestControl = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it == groupsByName_.end()) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
        response->set_reason("未找到 AGC 控制组");
        return grpc::Status::OK;
      }
      if (it->second.state == AGCProto::GROUP_STATE_PENDING_DELETE) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
        response->set_reason("AGC 控制组处于待删除状态");
        LOG_WARNING("AGC 拒绝控制状态命令: group_name={}, tag={}, 原因=控制组处于待删除状态", groupName, request.dst().tag());
        return grpc::Status::OK;
      }
      if (!request.value().has_bool_value()) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
        response->set_reason("AGC 控制点仅接受 BOOL 类型");
        LOG_WARNING("AGC 拒绝控制状态命令: group_name={}, tag={}, 原因=控制点仅接受 BOOL 类型", groupName, request.dst().tag());
        return grpc::Status::OK;
      }
      const bool value = request.value().bool_value();
      if (isFunctionPoint && !it->second.remoteEnabled) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
        response->set_reason("AGC 当前不允许远方操作");
        LOG_WARNING("AGC 拒绝功能投入命令: group_name={}, value={}, 原因=AGC 当前不允许远方操作", groupName, value);
        return grpc::Status::OK;
      }
      if (isFunctionPoint) {
        if (it->second.functionEnabled != value) {
          it->second.functionEnabled = value;
          ++it->second.controlRevision;
          it->second.powerFeedback = {};
          std::fill(it->second.hasLastPublishedMemberSetpoint.begin(),
                    it->second.hasLastPublishedMemberSetpoint.end(),
                    false);
          std::fill(it->second.lastMemberSetpointPublishedAt.begin(),
                    it->second.lastMemberSetpointPublishedAt.end(),
                    std::chrono::steady_clock::time_point{});
          publishState = true;
          requestControl = value && it->second.state == AGCProto::GROUP_STATE_RUNNING;
        }
      } else if (it->second.remoteEnabled != value) {
        it->second.remoteEnabled = value;
        publishState = true;
      }
      response->set_status(DataCenterProto::COMMAND_ACCEPTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
      response->set_requested_value(value ? 1.0 : 0.0);
      response->set_accepted_value(value ? 1.0 : 0.0);
      response->set_reason(isFunctionPoint ? "AGC 功能投入状态已更新" : "AGC 远方操作状态已更新");
      LOG_INFO("AGC 已接受控制状态命令: group_name={}, tag={}, value={}, 状态已变化={}", groupName, request.dst().tag(), value, publishState);
    }
    if (publishState) {
      publishControlStatePoints(groupName, isFunctionPoint ? "同步功能投入命令" : "同步远方操作命令");
    }
    if (requestControl) {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it != groupsByName_.end()) {
        requestControlLocked(groupName, &it->second, "功能重新投入", functionTag);
      }
    }
    return grpc::Status::OK;
  }

  Decimal raw;
  if (!pointValueToDecimal(request.value(), &raw)) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
    response->set_reason("命令点值类型不支持");
    return grpc::Status::OK;
  }

  std::shared_ptr<std::mutex> outputMutex;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it != groupsByName_.end()) {
      outputMutex = it->second.outputMutex;
    }
  }
  std::unique_lock<std::mutex> outputLock;
  if (outputMutex) {
    outputLock = std::unique_lock<std::mutex>(*outputMutex);
  }

  AGCProto::GroupConfig config;
  uint32_t connId = 0;
  bool periodicAllocation = false;
  std::optional<Decimal> repeatedTarget;
  WriteStepCursor stepCursor;
  ControlInput input;
  uint64_t controlRevision = 0;
  if (!primeMemberControlInputs(groupName)) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
    response->set_reason("AGC 成员方向闭锁快照暂不可用");
    return grpc::Status::OK;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
      response->set_reason("未找到 AGC 控制组");
      return grpc::Status::OK;
    }
    if (it->second.state != AGCProto::GROUP_STATE_RUNNING) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_GROUP_NOT_RUNNING);
      response->set_reason("AGC 控制组未运行");
      return grpc::Status::OK;
    }
    if (it->second.tuningStatus.state() == AGCProto::TUNING_STATE_RUNNING) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
      response->set_reason("AGC 正在自动调试，暂不接受正式总目标命令");
      return grpc::Status::OK;
    }
    if (!it->second.remoteEnabled) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
      response->set_reason("AGC 当前不允许远方操作");
      LOG_WARNING("AGC 拒绝同步总有功命令: group_name={}, 原因=AGC 当前不允许远方操作", groupName);
      return grpc::Status::OK;
    }
    if (!it->second.functionEnabled) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
      response->set_reason("AGC 功能未投入");
      LOG_WARNING("AGC 拒绝同步总有功命令: group_name={}, 原因=AGC 功能未投入", groupName);
      return grpc::Status::OK;
    }
    if (it->second.cmdTag.empty() || request.dst().tag() != it->second.cmdTag) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
      response->set_reason("目的点不是 AGC 总有功命令点");
      return grpc::Status::OK;
    }

    if (request.has_agvc_setpoint_spec()) {
      const auto &current = it->second.config;
      const auto &command = current.p_cmd();
      if (it->second.outputMutex != outputMutex ||
          !AGVC::MatchesUpperSetpoint(request, it->second.connId, DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER,
                                      current.control_mode(), command.signal(), command.mode() == AGCProto::VALUE_MODE_DELTA,
                                      command.delta_base(), command.base_tag())) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
        response->set_reason("AGC 控制组或有功命令参数已变化，请刷新后重新确认");
        LOG_WARNING("AGC 拒绝过期的上位机调节指令: group_name={}, request_id={}", groupName, request.request_id());
        return grpc::Status::OK;
      }
    }
    config = it->second.config;
    connId = it->second.connId;
    periodicAllocation = isPeriodicAllocationMode(config);
    stepCursor = it->second.stepCursor;
    input.hasCmdRaw = true;
    input.cmdRaw = raw;
    input.baseRawByTag = it->second.baseRawByTag;
    refreshMemberAvailabilityLocked(&it->second);
    input.memberAvailable = it->second.memberAvailable;
    input.includePassiveMembersWithAvailability = it->second.memberIndexesByCommunicationTag.empty();
    copyMemberMeasurementsLocked(it->second, &input);
    copyMemberMaintenanceInputsLocked(it->second, &input);
    expirePowerFeedbackLocked(&it->second);
    const auto &feedback = it->second.powerFeedback;
    const bool sameCommand = it->second.hasCmdRaw && sameValue(it->second.cmdRaw, raw);
    if (sameCommand && config.p_cmd().mode() != AGCProto::VALUE_MODE_DELTA &&
        feedback.revision == it->second.controlRevision && feedback.published != 0 &&
        !feedback.incomplete && !feedback.Expired() &&
        (!feedback.writePointRevision || mskdsp::agc::WritePointsCurrent(feedback.writePointRevision))) {
      // 首笔写后回读可能仍在排队，不能因主站重复同一目标就替换标识或再积分。
      repeatedTarget = feedback.programmedTotalKw;
    }
    if (periodicAllocation && sameCommand) {
      input.periodicReductionBaselineKw = it->second.periodicReductionBaselineKw;
    }
    input.hasLastMemberTargetKw = it->second.hasLastMemberTargetKw;
    input.lastMemberTargetKw = it->second.lastMemberTargetKw;
    input.hasLastDesiredTotalKw = it->second.hasLastDesiredTotalKw;
    input.lastDesiredTotalKw = it->second.lastDesiredTotalKw;
    input.controlProfile = it->second.controlProfile;
    input.integralMemoryKw = it->second.integralMemoryKw;
    input.enableFeedbackCorrection = !periodicAllocation && !repeatedTarget;
    copyMemberDirectionInputsLocked(it->second, &input);
  }

  const auto defaultOutput = ComputeDefaultPointOutput(config, input);
  response->set_lower_limit_decimal(defaultOutput.dynamicLowerKw.ToFixedString());
  response->set_upper_limit_decimal(defaultOutput.dynamicUpperKw.ToFixedString());
  response->set_lower_limit(numeric::ToLegacyDouble(defaultOutput.dynamicLowerKw));
  response->set_upper_limit(numeric::ToLegacyDouble(defaultOutput.dynamicUpperKw));

  auto outputOpt = ComputeControlOutput(config, input, weightedStrategy_);
  if (!outputOpt) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
    response->set_reason("AGC 控制计算无法生成输出");
    return grpc::Status::OK;
  }
  auto &output = *outputOpt;
  response->set_requested_value_decimal(output.desiredTotalKw.ToFixedString());
  response->set_accepted_value_decimal(output.actualTargetKw.ToFixedString());
  response->set_requested_value(numeric::ToLegacyDouble(output.desiredTotalKw));
  response->set_accepted_value(numeric::ToLegacyDouble(output.actualTargetKw));

  auto rejectedUnallocated = output.unallocatedKw;
  const bool maintenanceLimited = std::ranges::any_of(
      input.memberMaintenanceBlocked, [](bool blocked) { return blocked; });
  const bool directionLimited = std::ranges::any_of(
      input.memberDirectionConstraints, [](const auto &constraint) {
        return constraint.increaseBlocked || constraint.decreaseBlocked;
      });
  if (maintenanceLimited || directionLimited) {
    // 检修和外部闭锁可以暂时限制下发，越限校验保留原有通信、量测和静态约束。
    auto unrestrictedInput = input;
    unrestrictedInput.memberDirectionConstraints.clear();
    if (maintenanceLimited) {
      unrestrictedInput.memberMaintenanceBlocked.clear();
      unrestrictedInput.hasDesiredTotalOverride = true;
      unrestrictedInput.desiredTotalOverrideKw = output.desiredTotalKw;
    }
    const auto unrestricted = ComputeControlOutput(config, unrestrictedInput, weightedStrategy_);
    if (!unrestricted) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
      response->set_reason(maintenanceLimited ? "AGC 控制计算无法验证检修限制前的范围" : "AGC 控制计算无法验证未闭锁范围");
      return grpc::Status::OK;
    }
    rejectedUnallocated = unrestricted->unallocatedKw;
  }
  const bool clampedAtUpperLimit =
      config.upper_limit_policy() == AGCProto::UPPER_LIMIT_POLICY_CLAMP &&
      (config.p_cmd().mode() == AGCProto::VALUE_MODE_ABSOLUTE ||
       config.p_cmd().mode() == AGCProto::VALUE_MODE_UNSPECIFIED) &&
      rejectedUnallocated > numeric::Zero() && output.unallocatedKw > numeric::Zero();
  if (!rejectedUnallocated.IsZero() && !clampedAtUpperLimit) {
    response->set_status(DataCenterProto::COMMAND_REJECTED);
    if (rejectedUnallocated > numeric::Zero()) {
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
      response->set_reason("总有功目标超过当前可调上限");
    } else {
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BELOW_LOWER_LIMIT);
      response->set_reason("总有功目标低于当前可调下限");
    }
    LOG_WARNING("AGC 拒绝同步总有功命令: group_name={}, requested_kw={}, lower_kw={}, upper_kw={}, actual_target_kw={}, unallocated_kw={}",
                groupName,
                output.desiredTotalKw.ToFixedString(),
                defaultOutput.dynamicLowerKw.ToFixedString(),
                defaultOutput.dynamicUpperKw.ToFixedString(),
                output.actualTargetKw.ToFixedString(),
                rejectedUnallocated.ToFixedString());
    return grpc::Status::OK;
  }

  DataCenterProto::PointUpdate commandUpdate;
  commandUpdate.set_src_conn_id(request.src().conn_id());
  commandUpdate.set_src_tag(request.src().tag());
  commandUpdate.set_dst_conn_id(connId);
  commandUpdate.set_dst_tag(request.dst().tag());
  commandUpdate.mutable_value()->CopyFrom(request.value());
  commandUpdate.set_ts_ms(request.ts_ms());
  commandUpdate.set_quality(request.quality());

  // 仅在命令通过校验后记录本次绝对总目标。订阅回放、周期重算、调试和反馈修正均不改写它。
  const auto publishAcceptedCommand = [&](std::string_view trigger) {
    {
      std::lock_guard lock(mu_);
      const auto it = groupsByName_.find(groupName);
      if (it == groupsByName_.end() || it->second.outputMutex != outputMutex) return;
      it->second.acceptedTotalKw = output.desiredTotalKw;
    }
    publishCommandEchoPoint(connId, config.p_cmd(), commandUpdate);
    publishDefaultLimitPoints(groupName, trigger);
  };

  if (repeatedTarget) {
    // 权限、闭锁、缺测和范围仍按当前状态校验。回显本次输入，保留本轮实际设定和。
    publishAcceptedCommand("相同总有功目标");
    response->set_accepted_value_decimal(repeatedTarget->ToFixedString());
    response->set_accepted_value(numeric::ToLegacyDouble(*repeatedTarget));
    response->set_status(DataCenterProto::COMMAND_ACCEPTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
    response->set_reason(clampedAtUpperLimit ? "AGC 保持本轮限幅后的设点" : "AGC 保持本轮已发布的设点");
    return grpc::Status::OK;
  }

  if (periodicAllocation) {
    // 周期分配模式执行与事件触发模式相同的范围和缺测校验，再仅缓存最新命令。
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING) {
        response->set_status(DataCenterProto::COMMAND_REJECTED);
        response->set_reject_code(DataCenterProto::COMMAND_REJECT_GROUP_NOT_RUNNING);
        response->set_reason("AGC 控制组状态已变化，命令未排队");
        return grpc::Status::OK;
      }
      it->second.cmdRaw = raw;
      it->second.hasCmdRaw = true;
      ++it->second.commandRevision;
      it->second.periodicReductionBaselineKw = output.periodicReductionBaselineKw;
      it->second.hasDirectResolvedDesiredTotalKw = !input.memberAvailable.empty() ||
                                                   !input.memberMaintenanceBlocked.empty() ||
                                                   !input.memberDirectionConstraints.empty();
      it->second.directResolvedCommandRevision = it->second.commandRevision;
      it->second.directResolvedDesiredTotalKw = output.desiredTotalKw;
      ++it->second.controlRevision;
      requestControlLocked(groupName, &it->second, "周期分配同步命令", request.dst().tag());
    }
    publishAcceptedCommand("周期分配同步命令");
    response->set_status(DataCenterProto::COMMAND_ACCEPTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
    response->set_reason(clampedAtUpperLimit ? "AGC 总有功命令已接受，将按计算与命令周期限幅下发"
                                            : "AGC 周期分配模式已缓存命令，将按计算与命令周期下发");
    LOG_INFO("AGC 周期分配模式缓存同步总有功命令: group_name={}, desired_total_kw={}, actual_target_kw={}, 上限限幅={}, 计算周期={}秒, 命令周期={}秒",
             groupName,
             output.desiredTotalKw.ToFixedString(),
             output.actualTargetKw.ToFixedString(),
             clampedAtUpperLimit,
             config.calculation_execution_period_seconds(),
             config.command_control_period_seconds());
    return grpc::Status::OK;
  }

  // 通过原有范围校验后才做整组分档，避免把可编码的舍入误差当成越限。
  ApplyAutomaticSteps(connId, config, input, stepCursor, output);
  response->set_accepted_value_decimal(output.actualTargetKw.ToFixedString());
  response->set_accepted_value(numeric::ToLegacyDouble(output.actualTargetKw));
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_GROUP_NOT_RUNNING);
      response->set_reason("AGC 控制组状态已变化，命令未执行");
      return grpc::Status::OK;
    }
    it->second.cmdRaw = raw;
    it->second.hasCmdRaw = true;
    ++it->second.commandRevision;
    it->second.directResolvedCommandRevision = it->second.commandRevision;
    it->second.directResolvedDesiredTotalKw = output.desiredTotalKw;
    it->second.hasDirectResolvedDesiredTotalKw = !input.memberAvailable.empty() ||
                                                 !input.memberMaintenanceBlocked.empty() ||
                                                 !input.memberDirectionConstraints.empty();
    ++it->second.controlRevision;
    controlRevision = it->second.controlRevision;
    it->second.hasLastDesiredTotalKw = output.hasLastDesiredTotalKw;
    it->second.lastDesiredTotalKw = output.nextLastDesiredTotalKw;
    it->second.hasLastMemberTargetKw = output.hasLastMemberTargetKw;
    it->second.lastMemberTargetKw = output.nextLastMemberTargetKw;
    it->second.integralMemoryKw = output.nextIntegralMemoryKw;
    it->second.hasLastUnallocatedKw = false;
    it->second.lastUnallocatedKw = Decimal{};
  }

  publishAcceptedCommand("同步命令执行");

  const auto quality = DataCenterProto::QUALITY_GOOD;
  if (config.has_outputs()) {
    const auto &outputs = config.outputs();
    if (output.publishTotalMeas) {
      (void)dataCenter_.PublishDecimal(connId, outputs.p_total_meas().tag(), output.totalMeasKw.ToFixedString(), quality, 0);
    }
    if (output.publishTotalTarget) {
      (void)dataCenter_.PublishDecimal(connId, outputs.p_total_target().tag(), output.actualTargetKw.ToFixedString(), quality, 0);
    }
    if (output.publishTotalError) {
      (void)dataCenter_.PublishDecimal(connId, outputs.p_total_error().tag(), output.totalErrorKw.ToFixedString(), quality, 0);
    }
  }

  (void)publishMemberSetpoints(groupName,
                               connId,
                               config,
                               output,
                               quality,
                               controlRevision,
                               "同步总有功命令");

  response->set_status(DataCenterProto::COMMAND_ACCEPTED);
  response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  response->set_reason(clampedAtUpperLimit ? "AGC 同步总有功命令已接受并限幅执行"
                                          : "AGC 同步总有功命令已接受并执行");
  LOG_INFO("AGC 已执行同步总有功命令: group_name={}, requested_kw={}, actual_target_kw={}, 上限限幅={}",
           groupName,
           output.desiredTotalKw.ToFixedString(),
           output.actualTargetKw.ToFixedString(),
           clampedAtUpperLimit);
  return grpc::Status::OK;
}

bool GroupManager::pointValueToDecimal(const DataCenterProto::PointValue &v, Decimal *out) {
  if (out == nullptr) {
    return false;
  }
  switch (v.kind_case()) {
  case DataCenterProto::PointValue::kDoubleValue: {
    auto value = Decimal::FromDouble(v.double_value());
    if (!value.has_value()) {
      LOG_WARNING("AGC 拒绝非有限 double 点值");
      return false;
    }
    *out = *value;
    return true;
  }
  case DataCenterProto::PointValue::kIntValue: {
    auto value = Decimal::FromInt64(v.int_value());
    if (!value.has_value()) {
      LOG_WARNING("AGC 整数点值超出 Decimal20 范围");
      return false;
    }
    *out = *value;
    return true;
  }
  case DataCenterProto::PointValue::kBoolValue:
    *out = v.bool_value() ? numeric::One() : numeric::Zero();
    return true;
  case DataCenterProto::PointValue::kDecimalValue: {
    auto decimal = mskdsp::numeric::Decimal20::Parse(v.decimal_value());
    if (!decimal.has_value()) {
      LOG_WARNING("AGC decimal_value 解析失败: {}",
                  mskdsp::numeric::DecimalErrorMessage(decimal.error()));
      return false;
    }
    *out = *decimal;
    return true;
  }
  default:
    return false;
  }
}

std::unordered_set<std::string> GroupManager::collectConfiguredTags(const AGCProto::GroupConfig &config) {
  std::unordered_set<std::string> tags;
  for (const auto &point : DefaultPointDefinitions()) {
    tags.emplace(point.tag);
  }
  if (config.has_p_cmd() && config.p_cmd().has_signal() && !config.p_cmd().signal().tag().empty()) {
    tags.emplace(config.p_cmd().signal().tag());
    if (config.p_cmd().mode() == AGCProto::VALUE_MODE_DELTA && config.p_cmd().delta_base() == AGCProto::DELTA_BASE_BASE_TAG &&
        !config.p_cmd().base_tag().empty()) {
      tags.emplace(config.p_cmd().base_tag());
    }
  }

  if (config.has_outputs()) {
    const auto &o = config.outputs();
    if (o.has_p_total_meas() && !o.p_total_meas().tag().empty()) {
      tags.emplace(o.p_total_meas().tag());
    }
    if (o.has_p_total_target() && !o.p_total_target().tag().empty()) {
      tags.emplace(o.p_total_target().tag());
    }
    if (o.has_p_total_error() && !o.p_total_error().tag().empty()) {
      tags.emplace(o.p_total_error().tag());
    }
  }

  for (const auto &m : config.members()) {
    if (m.has_communication_state()) tags.emplace(m.communication_state().tag());
    if (m.has_maintenance_status()) tags.emplace(m.maintenance_status().tag());
    if (m.has_increase_block_input()) tags.emplace(m.increase_block_input().tag());
    if (m.has_decrease_block_input()) tags.emplace(m.decrease_block_input().tag());
    if (m.has_p_meas() && !m.p_meas().tag().empty()) {
      tags.emplace(m.p_meas().tag());
    }
    if (m.has_p_set() && m.p_set().has_signal() && !m.p_set().signal().tag().empty()) {
      tags.emplace(m.p_set().signal().tag());
      if (m.p_set().mode() == AGCProto::VALUE_MODE_DELTA && m.p_set().delta_base() == AGCProto::DELTA_BASE_BASE_TAG &&
          !m.p_set().base_tag().empty()) {
        tags.emplace(m.p_set().base_tag());
      }
    }
  }
  return tags;
}

std::unordered_set<std::string> GroupManager::collectAllTags(const AGCProto::GroupConfig &config) {
  auto tags = collectConfiguredTags(config);
  const auto echoes = MemberCommandEchoTags(config);
  for (size_t i = 0; i < echoes.size(); ++i) {
    const auto &member = config.members(static_cast<int>(i));
    if (!echoes[i].empty()) {
      tags.emplace(echoes[i]);
    } else if (member.controllable()) {
      LOG_WARNING("AGC 跳过单机命令回显，设点不唯一或回显标签已被占用: 组名={}, 成员={}, 设点={}",
                  config.group_name(), member.member_name(), member.p_set().signal().tag());
    }
  }
  return tags;
}

void GroupManager::rebuildTagCache(GroupRuntime *g, bool resetPublishedTargets) {
  if (g == nullptr) {
    return;
  }
  g->cmdTag.clear();
  g->memberCommandEchoTags = MemberCommandEchoTags(g->config);
  g->memberIndexesByMeasTag.clear();
  g->memberIndexesByCommunicationTag.clear();
  g->maintenanceInputByTag.clear();
  g->memberMaintenanceRuntime.clear();
  g->directionInputByTag.clear();
  g->memberControlInputsPrimed = false;
  g->powerFeedback = {};
  g->limitsDirty = false;
  g->memberAvailable.clear();
  g->baseTags.clear();
  g->subscribeTags.clear();

  // 重新订阅必须从新快照建立输入，不能因沿用上次运行同值命令而漏掉首轮控制。
  g->hasCmdRaw = false;
  g->cmdRaw = Decimal{};
  g->baseRawByTag.clear();

  const auto memberCount = static_cast<size_t>(g->config.members_size());
  g->hasMemberMeasRaw.assign(memberCount, false);
  g->memberMeasRaw.assign(memberCount, Decimal{});
  g->memberMeasurementValidity.assign(memberCount, {});
  g->memberCommunicationHealthy.assign(memberCount, false);
  g->memberCommunicationSourceTs.assign(memberCount, 0);
  g->memberCommunicationReceivedAt.assign(memberCount, {});
  g->commandRevision = 0;
  g->stepCursor = {};
  g->periodicReductionBaselineKw.reset();
  g->directResolvedCommandRevision = 0;
  g->hasDirectResolvedDesiredTotalKw = false;
  g->directResolvedDesiredTotalKw = Decimal{};
  g->hasLastMemberTargetKw.assign(memberCount, false);
  g->lastMemberTargetKw.assign(memberCount, Decimal{});
  g->hasLastPublishedMemberSetpoint.assign(memberCount, false);
  g->lastPublishedMemberSetpointKw.assign(memberCount, Decimal{});
  if (resetPublishedTargets) {
    g->acceptedTotalKw.reset();
    g->hasPublishedMemberTargetKw.assign(memberCount, false);
    g->publishedMemberTargetKw.assign(memberCount, Decimal{});
  }
  g->lastMemberSetpointPublishedAt.assign(memberCount, std::chrono::steady_clock::time_point{});
  g->hasLastControlMemberMeasKw.assign(memberCount, false);
  g->lastControlMemberMeasKw.assign(memberCount, Decimal{});
  g->hasLastCommandPublishedAt = false;
  g->lastCommandPublishedAt = std::chrono::steady_clock::time_point{};
  g->lastControlTickAt = std::chrono::steady_clock::time_point{};
  ++g->controlRevision;

  if (g->config.has_p_cmd() && g->config.p_cmd().has_signal()) {
    g->cmdTag = g->config.p_cmd().signal().tag();
    if (!g->cmdTag.empty()) {
      g->subscribeTags.emplace_back(g->cmdTag);
    }
    if (g->config.p_cmd().mode() == AGCProto::VALUE_MODE_DELTA && g->config.p_cmd().delta_base() == AGCProto::DELTA_BASE_BASE_TAG &&
        !g->config.p_cmd().base_tag().empty()) {
      g->baseTags.emplace(g->config.p_cmd().base_tag());
    }
  }

  for (int i = 0; i < g->config.members_size(); ++i) {
    const auto &m = g->config.members(i);
    const auto addDirectionInput = [&](const AGCProto::SignalSpec &input, bool blocksIncrease) {
      g->directionInputByTag.emplace(input.tag(), GroupRuntime::DirectionInputBinding{static_cast<size_t>(i), blocksIncrease});
      g->subscribeTags.emplace_back(input.tag());
    };
    if (m.has_increase_block_input()) addDirectionInput(m.increase_block_input(), true);
    if (m.has_decrease_block_input()) addDirectionInput(m.decrease_block_input(), false);
    if (m.has_maintenance_status()) {
      const auto &tag = m.maintenance_status().tag();
      g->maintenanceInputByTag.emplace(tag, static_cast<size_t>(i));
      g->subscribeTags.emplace_back(tag);
    }
    if (m.has_communication_state() && !m.communication_state().tag().empty()) {
      g->memberIndexesByCommunicationTag[m.communication_state().tag()].push_back(static_cast<size_t>(i));
      g->subscribeTags.push_back(m.communication_state().tag());
    }
    if (m.has_p_meas() && !m.p_meas().tag().empty()) {
      auto &indexes = g->memberIndexesByMeasTag[m.p_meas().tag()];
      if (indexes.empty()) g->subscribeTags.emplace_back(m.p_meas().tag());
      indexes.push_back(static_cast<size_t>(i));
    }
    if (m.has_p_set() && m.p_set().mode() == AGCProto::VALUE_MODE_DELTA && m.p_set().delta_base() == AGCProto::DELTA_BASE_BASE_TAG &&
        !m.p_set().base_tag().empty()) {
      g->baseTags.emplace(m.p_set().base_tag());
    }
  }

  if (!g->maintenanceInputByTag.empty()) g->memberMaintenanceRuntime.resize(memberCount);

  if (g->directionInputByTag.empty()) {
    g->memberDirectionRuntime.clear();
  } else {
    if (resetPublishedTargets) g->memberDirectionRuntime.clear();
    g->memberDirectionRuntime.resize(memberCount);
    for (auto &member : g->memberDirectionRuntime) {
      member.constraint.validMeasurementRaw.reset();
      member.measurementSourceTsMs = 0;
    }
  }

  if (!g->memberIndexesByCommunicationTag.empty() ||
      std::ranges::any_of(g->config.members(), [](const AGCProto::MemberConfig &member) {
        return member.measurement_validity_ms() != 0;
      })) {
    g->memberAvailable.assign(memberCount, false);
    for (size_t i = 0; i < memberCount; ++i) {
      const auto &member = g->config.members(static_cast<int>(i));
      g->memberAvailable[i] = member.controllable() && !member.has_communication_state() &&
                              member.measurement_validity_ms() == 0;
    }
  }

  for (const auto &t : g->baseTags) {
    g->subscribeTags.emplace_back(t);
  }
}

void GroupManager::requestControlLocked(
    const std::string &groupName, GroupRuntime *g, std::string_view reason, std::string_view tag) {
  if (g == nullptr || g->state != AGCProto::GROUP_STATE_RUNNING || !g->controlTrigger) {
    return;
  }
  if (isPeriodicAllocationMode(g->config)) {
    const bool firstValidInput = g->hasCmdRaw && !g->hasLastCommandPublishedAt &&
                                 g->lastControlTickAt.time_since_epoch().count() == 0;
    g->controlTrigger->pending.store(true);
    if (firstValidInput) {
      g->controlTrigger->signal.release();
    }
    if (tag.empty()) {
      LOG_DEBUG("AGC 周期分配模式已缓存最新控制输入: group_name={}, 原因={}", groupName, reason);
    } else {
      LOG_DEBUG("AGC 周期分配模式已缓存最新控制输入: group_name={}, 原因={}, tag={}", groupName, reason, tag);
    }
    return;
  }
  if (!g->controlTrigger->pending.exchange(true)) {
    g->controlTrigger->signal.release();
    if (tag.empty()) {
      LOG_DEBUG("AGC 控制组已请求一次计算: 控制方式=事件触发, group_name={}, 原因={}", groupName, reason);
    } else {
      LOG_DEBUG("AGC 控制组已请求一次计算: 控制方式=事件触发, group_name={}, 原因={}, tag={}", groupName, reason, tag);
    }
  }
}

void GroupManager::publishControlStatePoints(const std::string &groupName, std::string_view trigger) {
  uint32_t connId = 0;
  bool functionEnabled = true;
  bool remoteEnabled = true;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return;
    }
    connId = it->second.connId;
    functionEnabled = it->second.functionEnabled;
    remoteEnabled = it->second.remoteEnabled;
  }
  if (connId == 0) {
    return;
  }

  const auto functionTag = defaultPointTag(AGCProto::DEFAULT_POINT_KIND_FUNCTION_ENABLE);
  const auto remoteTag = defaultPointTag(AGCProto::DEFAULT_POINT_KIND_REMOTE_OPERATION);
  DataCenterProto::PointValue functionValue;
  functionValue.set_bool_value(functionEnabled);
  auto status = dataCenter_.PublishValue(connId, std::string(functionTag), functionValue, DataCenterProto::QUALITY_GOOD, 0);
  if (!status.ok()) {
    LOG_ERROR("AGC 发布功能投入状态失败: group_name={}, conn_id={}, tag={}, value={}, 触发来源={}, 原因={}",
              groupName,
              connId,
              functionTag,
              functionEnabled,
              trigger,
              status.error_message());
  } else {
    LOG_DEBUG("AGC 已发布功能投入状态: group_name={}, conn_id={}, tag={}, value={}, 触发来源={}",
              groupName,
              connId,
              functionTag,
              functionEnabled,
              trigger);
  }

  DataCenterProto::PointValue remoteValue;
  remoteValue.set_bool_value(remoteEnabled);
  status = dataCenter_.PublishValue(connId, std::string(remoteTag), remoteValue, DataCenterProto::QUALITY_GOOD, 0);
  if (!status.ok()) {
    LOG_ERROR("AGC 发布远方操作状态失败: group_name={}, conn_id={}, tag={}, value={}, 触发来源={}, 原因={}",
              groupName,
              connId,
              remoteTag,
              remoteEnabled,
              trigger,
              status.error_message());
  } else {
    LOG_DEBUG("AGC 已发布远方操作状态: group_name={}, conn_id={}, tag={}, value={}, 触发来源={}",
              groupName,
              connId,
              remoteTag,
              remoteEnabled,
              trigger);
  }
}

bool GroupManager::refreshMemberAvailabilityLocked(GroupRuntime *g) {
  if (g == nullptr || g->memberAvailable.empty()) return false;
  const auto steadyNow = std::chrono::steady_clock::now();
  const auto systemNowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  bool changed = false;
  for (size_t index = 0; index < g->memberAvailable.size(); ++index) {
    const auto &member = g->config.members(static_cast<int>(index));
    bool communicationValid = true;
    if (member.has_communication_state()) {
      const int64_t timeoutMs = member.communication_timeout_ms() == 0 ? 30000 : member.communication_timeout_ms();
      const auto sourceTs = g->memberCommunicationSourceTs[index];
      communicationValid = g->memberCommunicationHealthy[index] && sourceTs > 0 &&
                           sourceTs <= systemNowMs && systemNowMs - sourceTs < timeoutMs &&
                           steadyNow - g->memberCommunicationReceivedAt[index] < std::chrono::milliseconds(timeoutMs);
    }
    const bool measurementValid = member.measurement_validity_ms() == 0 ||
                                  steadyNow < g->memberMeasurementValidity[index].validUntil;
    const bool available = member.controllable() && communicationValid && measurementValid;
    if (g->memberAvailable[index] == available) continue;
    g->memberAvailable[index] = available;
    changed = true;
    g->hasLastMemberTargetKw[index] = false;
    g->hasLastPublishedMemberSetpoint[index] = false;
    g->hasPublishedMemberTargetKw[index] = false;
    LOG_INFO("AGC 成员参与资格变化: group_name={}, member_name={}, 参与调节={}, 通信有效={}, 量测有效={}",
             g->config.group_name(), member.member_name(), available, communicationValid, measurementValid);
  }
  if (changed) {
    invalidateMemberParticipationLocked(g, "成员参与资格变化，自动调试已中止，请确认通信和量测后重新调试");
    requestControlLocked(g->config.group_name(), g, "成员参与资格变化", "");
  }
  return changed;
}

void GroupManager::invalidateMemberParticipationLocked(GroupRuntime *g, const char *tuningError) {
  g->limitsDirty = true;
  ++g->controlRevision;
  g->powerFeedback = {};
  g->periodicReductionBaselineKw.reset();
  std::fill(g->integralMemoryKw.begin(), g->integralMemoryKw.end(), Decimal{});
  if (g->tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING) return;

  g->tuningStatus.set_state(AGCProto::TUNING_STATE_FAILED);
  g->tuningStatus.set_last_error(tuningError);
  g->tuningStatus.clear_candidate_profile();
  g->state = AGCProto::GROUP_STATE_STOPPED;
  if (g->controlThread.joinable()) g->controlThread.request_stop();
  if (g->dcSubscribeThread.joinable()) g->dcSubscribeThread.request_stop();
  if (g->controlTrigger) g->controlTrigger->signal.release();
  LOG_WARNING("AGC 成员参与条件中止自动调试: group_name={}", g->config.group_name());
}

void GroupManager::expirePowerFeedbackLocked(GroupRuntime *group) {
  auto &feedback = group->powerFeedback;
  if (!feedback.published || feedback.closed || !feedback.Expired()) return;
  if (feedback.Tracking(group->controlRevision)) {
    LOG_INFO("AGC 有功反馈观察超时: group_name={}, 已发布={}, 已反馈={}, 缺失={}, 待撤回补偿={}, 观察期秒={}",
             group->config.group_name(), feedback.published, feedback.received,
             feedback.published - feedback.received, feedback.outstanding, kPowerObservationWindow.count());
    group->lastControlTickAt = {};
  } else if (feedback.revision == group->controlRevision) {
    LOG_DEBUG("AGC 有功关联窗口结束，未收到配对反馈，沿用原控制路径: group_name={}, 已发布={}",
              group->config.group_name(), feedback.published);
  }
  // 已补偿时仅保留撤回所需的原目标和量测源，不再接纳过期标识。新指令可立即取代。
  if (feedback.HasConfirmedAdjustment() && feedback.revision == group->controlRevision) {
    feedback.closed = true;
    bool remaining = false;
    for (size_t i = 0; i < feedback.members.size(); ++i) {
      // 未确认生效的量到期后不再假定仍在爬坡，也不能作为回撤依据。
      if (!feedback.members[i].adjustmentConfirmed) {
        feedback.members[i].originalKw = group->publishedMemberTargetKw[i];
        feedback.members[i].firstAdjustedKw.reset();
        feedback.members[i].writeGrid.reset();
      } else if (feedback.members[i].originalKw != group->publishedMemberTargetKw[i]) {
        remaining = true;
      }
    }
    if (!remaining) feedback = {};
  } else {
    feedback = {};
  }
}

void GroupManager::checkMemberAvailabilityTimeouts(const std::string &groupName) {
  std::shared_ptr<std::mutex> outputMutex;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) return;
    const auto &feedback = it->second.powerFeedback;
    if (!it->second.limitsDirty && it->second.memberAvailable.empty() &&
        (feedback.published == 0 || feedback.closed || !feedback.Expired())) return;
    outputMutex = it->second.outputMutex;
  }
  std::lock_guard outputLock(*outputMutex);
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.outputMutex != outputMutex ||
        it->second.state != AGCProto::GROUP_STATE_RUNNING) return;
    expirePowerFeedbackLocked(&it->second);
    const bool changed = refreshMemberAvailabilityLocked(&it->second);
    // 事件模式中新发现的超时已唤醒下一轮计算，交给该轮发布，避免同一变化连续发布两遍。
    if (!it->second.limitsDirty || (changed && !isPeriodicAllocationMode(it->second.config))) return;
  }
  // 资格变化也可能在命令校验或下发前被发现，不能仅依赖本次超时检查的返回值。
  publishDefaultLimitPoints(groupName, "成员参与资格或固定出力变化", LimitPointScope::Dynamic);
}

bool GroupManager::primeMemberControlInputs(const std::string &groupName) {
  // 调用方持有输出锁，首轮下发使用成员状态和量测快照，不依赖流式快照的标签顺序。
  uint32_t connId = 0;
  bool hasDirectionInputs = false;
  std::vector<std::string> tags;
  std::shared_ptr<ControlTrigger> trigger;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING ||
        it->second.memberControlInputsPrimed) return true;
    const auto &group = it->second;
    hasDirectionInputs = !group.directionInputByTag.empty();
    if (!hasDirectionInputs && group.maintenanceInputByTag.empty()) return true;
    connId = group.connId;
    trigger = group.controlTrigger;
    std::unordered_set<std::string> uniqueTags;
    for (const auto &[tag, binding] : group.directionInputByTag) {
      uniqueTags.emplace(tag);
      uniqueTags.emplace(group.config.members(static_cast<int>(binding.memberIndex)).p_meas().tag());
    }
    for (const auto &[tag, index] : group.maintenanceInputByTag) {
      uniqueTags.emplace(tag);
      uniqueTags.emplace(group.config.members(static_cast<int>(index)).p_meas().tag());
    }
    tags.assign(uniqueTags.begin(), uniqueTags.end());
  }

  DataCenterProto::GetLatestResponse snapshot;
  const auto status = dataCenter_.GetLatest(connId, tags, &snapshot);
  if (!status.ok() && hasDirectionInputs) {
    LOG_WARNING("AGC 读取成员方向闭锁启动快照失败，暂缓下发: group_name={}, 原因={}", groupName, status.error_message());
    return false;
  }
  if (!status.ok()) {
    LOG_WARNING("AGC 读取成员检修状态启动快照失败，沿用已收到的订阅输入: group_name={}, 原因={}",
                groupName, status.error_message());
    snapshot.Clear();
  }

  std::lock_guard lock(mu_);
  const auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end() || it->second.controlTrigger != trigger || it->second.connId != connId) return false;
  auto &group = it->second;
  for (const auto &update : snapshot.updates()) {
    if (const auto maintenance = group.maintenanceInputByTag.find(update.dst_tag());
        maintenance != group.maintenanceInputByTag.end()) {
      handleMemberMaintenanceInputLocked(&group, maintenance->second, update);
    } else if (group.directionInputByTag.contains(update.dst_tag())) {
      handleMemberDirectionInputLocked(&group, update);
    } else if (const auto measurement = group.memberIndexesByMeasTag.find(update.dst_tag());
               measurement != group.memberIndexesByMeasTag.end()) {
      if (std::ranges::any_of(measurement->second, [&](size_t index) {
            return group.config.members(static_cast<int>(index)).has_maintenance_status();
          })) {
        handleUpdateLocked(&group, update);
      } else {
        for (const auto index : measurement->second) {
          handleMemberDirectionMeasurementLocked(&group, index, update);
        }
      }
    }
  }
  group.memberControlInputsPrimed = true;
  return true;
}

void GroupManager::copyMemberMeasurementsLocked(const GroupRuntime &g, ControlInput *input) {
  input->hasMemberMeasRaw = g.hasMemberMeasRaw;
  input->memberMeasRaw = g.memberMeasRaw;
  input->memberMeasurementGood.reserve(g.memberMeasurementValidity.size());
  for (const auto &measurement : g.memberMeasurementValidity) {
    input->memberMeasurementGood.push_back(measurement.good);
  }
}

bool GroupManager::isMemberMaintenanceBlocked(const GroupRuntime &g, size_t index) {
  return g.config.members(static_cast<int>(index)).has_maintenance_status() &&
         (index >= g.memberMaintenanceRuntime.size() || g.memberMaintenanceRuntime[index].status.value_or(true));
}

void GroupManager::copyMemberMaintenanceInputsLocked(const GroupRuntime &g, ControlInput *input) {
  if (g.maintenanceInputByTag.empty()) return;
  const auto memberCount = static_cast<size_t>(g.config.members_size());
  input->memberMaintenanceBlocked.resize(memberCount);
  for (size_t index = 0; index < memberCount; ++index) {
    input->memberMaintenanceBlocked[index] = isMemberMaintenanceBlocked(g, index);
  }
}

bool GroupManager::handleMemberMaintenanceInputLocked(
    GroupRuntime *g, size_t index, const DataCenterProto::PointUpdate &update) {
  auto &runtime = g->memberMaintenanceRuntime[index];
  if (update.ts_ms() < runtime.sourceTsMs) return false;
  runtime.sourceTsMs = update.ts_ms();
  std::optional<bool> status;
  if (update.value().has_bool_value() && update.quality() == DataCenterProto::QUALITY_GOOD &&
      (!update.has_quality_flags() || update.quality_flags() == 0)) {
    status = update.value().bool_value();
  }
  if (status == runtime.status) return false;
  const bool wasBlocked = runtime.status.value_or(true);
  const bool blocked = status.value_or(true);
  runtime.status = status;
  LOG_INFO("AGC 成员检修状态更新: group_name={}, member_name={}, tag={}, 状态={}",
           g->config.group_name(), g->config.members(static_cast<int>(index)).member_name(),
           update.dst_tag(), !status ? "输入无效，暂停设点" : (blocked ? "检修，暂停设点" : "非检修"));
  if (wasBlocked == blocked) return false;

  g->hasLastMemberTargetKw[index] = false;
  g->hasLastPublishedMemberSetpoint[index] = false;
  g->hasPublishedMemberTargetKw[index] = false;
  g->hasLastControlMemberMeasKw[index] = false;
  invalidateMemberParticipationLocked(g, "成员检修参与资格变化，自动调试已中止，请确认检修状态后重新调试");
  return true;
}

void GroupManager::copyMemberDirectionInputsLocked(const GroupRuntime &g, ControlInput *input) {
  input->memberDirectionConstraints.reserve(g.memberDirectionRuntime.size());
  for (const auto &member : g.memberDirectionRuntime) {
    input->memberDirectionConstraints.push_back(member.constraint);
  }
}

bool GroupManager::handleMemberDirectionInputLocked(GroupRuntime *g, const DataCenterProto::PointUpdate &update) {
  const auto found = g->directionInputByTag.find(update.dst_tag());
  if (found == g->directionInputByTag.end() || !update.value().has_bool_value() ||
      update.quality() != DataCenterProto::QUALITY_GOOD || (update.has_quality_flags() && update.quality_flags() != 0)) {
    return false;
  }
  const auto &binding = found->second;
  auto &member = g->memberDirectionRuntime[binding.memberIndex];
  auto &sourceTsMs = binding.blocksIncrease ? member.increaseSourceTsMs : member.decreaseSourceTsMs;
  if (update.ts_ms() < sourceTsMs) return false;
  sourceTsMs = update.ts_ms();
  auto &blocked = binding.blocksIncrease ? member.constraint.increaseBlocked : member.constraint.decreaseBlocked;
  if (blocked == update.value().bool_value()) return false;
  blocked = update.value().bool_value();
  ++g->controlRevision;
  LOG_INFO("AGC 成员外部方向闭锁变化: group_name={}, member_name={}, tag={}, 方向={}, 闭锁={}",
           g->config.group_name(), g->config.members(static_cast<int>(binding.memberIndex)).member_name(),
           update.dst_tag(), binding.blocksIncrease ? "增出力" : "减出力", blocked);
  return true;
}

bool GroupManager::handleMemberDirectionMeasurementLocked(
    GroupRuntime *g, size_t index, const DataCenterProto::PointUpdate &update) {
  if (index >= g->memberDirectionRuntime.size()) return false;
  const auto &config = g->config.members(static_cast<int>(index));
  if (!config.has_increase_block_input() && !config.has_decrease_block_input()) return false;
  auto &member = g->memberDirectionRuntime[index];
  auto &constraint = member.constraint;
  if (constraint.publishedTargetKw || update.ts_ms() < member.measurementSourceTsMs) return false;
  bool fresh = true;
  if (config.measurement_validity_ms() != 0) {
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (update.ts_ms() <= 0 || update.ts_ms() > nowMs) return false;
    fresh = nowMs - update.ts_ms() < config.measurement_validity_ms();
  }
  member.measurementSourceTsMs = update.ts_ms();
  Decimal raw;
  const bool good = fresh && update.quality() == DataCenterProto::QUALITY_GOOD &&
                    (!update.has_quality_flags() || update.quality_flags() == 0) &&
                    !update.value().has_bool_value() && pointValueToDecimal(update.value(), &raw);
  const auto value = good ? std::optional<Decimal>(raw) : std::nullopt;
  const bool changed = constraint.validMeasurementRaw != value;
  constraint.validMeasurementRaw = value;
  if (!changed || (!constraint.increaseBlocked && !constraint.decreaseBlocked)) return false;
  ++g->controlRevision;
  return true;
}

bool GroupManager::handleUpdateLocked(GroupRuntime *g, const DataCenterProto::PointUpdate &update) {
  if (g == nullptr) {
    return false;
  }
  const auto &tag = update.dst_tag();
  if (const auto maintenance = g->maintenanceInputByTag.find(tag); maintenance != g->maintenanceInputByTag.end()) {
    return handleMemberMaintenanceInputLocked(g, maintenance->second, update);
  }
  if (g->directionInputByTag.contains(tag)) {
    return handleMemberDirectionInputLocked(g, update);
  }
  if (const auto health = g->memberIndexesByCommunicationTag.find(tag);
      health != g->memberIndexesByCommunicationTag.end()) {
    Decimal value;
    const bool healthy = pointValueToDecimal(update.value(), &value) && value == numeric::One() &&
                         update.quality() == DataCenterProto::QUALITY_GOOD &&
                         (!update.has_quality_flags() || update.quality_flags() == 0);
    for (const size_t index : health->second) {
      // 旧正常快照不得延长心跳；旧异常仍按保守原则撤销可用性。
      if (healthy && update.ts_ms() <= g->memberCommunicationSourceTs[index]) continue;
      g->memberCommunicationHealthy[index] = healthy;
      g->memberCommunicationSourceTs[index] = std::max(g->memberCommunicationSourceTs[index], update.ts_ms());
      g->memberCommunicationReceivedAt[index] = std::chrono::steady_clock::now();
    }
    return refreshMemberAvailabilityLocked(g);
  }
  Decimal raw;
  const bool hasRaw = pointValueToDecimal(update.value(), &raw);

  if (!g->cmdTag.empty() && tag == g->cmdTag) {
    if (!hasRaw) return false;
    const auto changed = !g->hasCmdRaw || !sameValue(g->cmdRaw, raw);
    g->cmdRaw = raw;
    g->hasCmdRaw = true;
    if (changed) {
      ++g->commandRevision;
      g->periodicReductionBaselineKw.reset();
      g->hasDirectResolvedDesiredTotalKw = false;
      ++g->controlRevision;
      std::fill(g->integralMemoryKw.begin(), g->integralMemoryKw.end(), Decimal{});
      LOG_DEBUG("AGC 收到新的总目标，已清空本次运行积分记忆: group_name={}, tag={}", g->config.group_name(), tag);
    }
    return changed;
  }

  const auto measurement = g->memberIndexesByMeasTag.find(tag);
  const auto nowMs = measurementNowMs();
  const auto now = std::chrono::steady_clock::now();
  const auto sourceTs = update.ts_ms();
  const bool good = hasRaw && !update.value().has_bool_value() &&
                    update.quality() == DataCenterProto::QUALITY_GOOD &&
                    (!update.has_quality_flags() || update.quality_flags() == 0);
  const bool marked = measurement != g->memberIndexesByMeasTag.end() && update.has_agc_feedback() &&
                      g->tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING;
  if (marked) expirePowerFeedbackLocked(g);
  auto &round = g->powerFeedback;
  const bool measurementBase = measurement != g->memberIndexesByMeasTag.end() &&
                               (marked || round.Tracking(g->controlRevision));
  bool changed = false;
  if (hasRaw && !measurementBase && g->baseTags.contains(tag)) {
    auto it = g->baseRawByTag.find(tag);
    changed = (it == g->baseRawByTag.end()) || !sameValue(it->second, raw);
    g->baseRawByTag[tag] = raw;
    if (changed) ++g->controlRevision;
  }
  if (measurement == g->memberIndexesByMeasTag.end()) return changed;

  bool checkAvailability = false;
  for (const auto idx : measurement->second) {
    const auto &member = g->config.members(static_cast<int>(idx));
    const auto validityMs = member.measurement_validity_ms();
    auto &validity = g->memberMeasurementValidity[idx];
    if (marked || round.Tracking(g->controlRevision)) {
      if (sourceTs <= 0 || sourceTs > nowMs || sourceTs < validity.sourceTsMs ||
          (good && sourceTs == validity.sourceTsMs)) continue;
      if (measurementBase && good && g->baseTags.contains(tag)) g->baseRawByTag[tag] = raw;
      changed |= marked || validity.good != good || validity.sourceConnId != update.src_conn_id() ||
                 validity.sourceTag != update.src_tag();
    }

    if (round.revision == g->controlRevision && idx < round.members.size() &&
        g->tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING) {
      auto &observation = round.members[idx];
      const bool first = observation.observedAtMs == 0;
      const auto measured = engineeringValue(member.p_meas(), raw);
      const bool observing = good && measured && !round.Expired();
      // 写应答未确认的成员仍可刷新过期的量测。即使数值相同也要重算汇总品质，不补记写后确认。
      if (!marked && observing && first && !observation.token.empty() && round.Tracking(g->controlRevision) &&
          sourceTs >= observation.sentAtMs && !FreshPowerTotalSample(validity.sourceTsMs, nowMs, validityMs) &&
          FreshPowerTotalSample(sourceTs, nowMs, validityMs)) {
        changed = true;
        LOG_DEBUG("AGC 无关联实测更新过期样本，重算有功汇总品质: group_name={}, tag={}, 原时标={}, 新时标={}",
                  g->config.group_name(), tag, validity.sourceTsMs, sourceTs);
      }
      if (marked && observing && measurement->second.size() == 1 &&
          observation.Accept(update, g->connId, *measured, nowMs, validityMs)) {
        const auto &programmed = g->publishedMemberTargetKw[idx];
        if (member.has_p_set() && member.p_set().mode() != AGCProto::VALUE_MODE_DELTA) {
          const bool alreadyInvalid = observation.invalidWriteGrid;
          observation.RecordWriteGrid(update.agc_feedback(), programmed);
          if (!alreadyInvalid && observation.invalidWriteGrid) {
            LOG_WARNING("AGC 写点步长无效或本轮编码参数变化，停用该成员的反馈调节: group_name={}, tag={}, 标识={}",
                        g->config.group_name(), tag, observation.token);
          }
        }
        // 校验写点步长后再比较当前成员的绝对目标。未到位时仍由 Accept 按连续同值判断稳定。
        const auto &encoded = observation.EncodedKw(programmed);
        const bool reached = !observation.invalidWriteGrid && *measured == encoded;
        if (reached) observation.stationary = true;
        if (first) {
          ++round.received;
          LOG_DEBUG("AGC 收到本轮首次有效实测: group_name={}, tag={}, 标识={}, 已反馈={}, 已发布={}, 实测_kw={}, 到位={}",
                    g->config.group_name(), tag, observation.token, round.received, round.published, measured->ToFixedString(), reached);
        }
        if (round.adjustmentUsed) {
          observation.adjustmentConfirmed |= observation.ConfirmsAdjustment(encoded, *measured);
        }
        if (g->config.p_cmd().mode() == AGCProto::VALUE_MODE_DELTA) {
          // 回填后仍使用首次解析的绝对目标，不能重新叠加原增量。
          g->hasDirectResolvedDesiredTotalKw = true;
          g->directResolvedCommandRevision = g->commandRevision;
          g->directResolvedDesiredTotalKw = round.desiredTotalKw;
        }
        changed = true;
      } else if (!marked && observing && update.src_conn_id() != 0 && !update.src_tag().empty() &&
                 (observation.sourceConnId == 0 || (observation.sourceConnId == update.src_conn_id() &&
                                                   observation.sourceTag == update.src_tag())) &&
                 observation.ObserveUnchanged(*measured, sourceTs, nowMs, validityMs)) {
        observation.sourceConnId = update.src_conn_id();
        observation.sourceTag = update.src_tag();
        changed |= round.Tracking(g->controlRevision);
      } else if (marked || !good || !g->hasMemberMeasRaw[idx] || raw != g->memberMeasRaw[idx] ||
                 observation.sourceConnId != update.src_conn_id() || observation.sourceTag != update.src_tag()) {
        // 旧标识和普通样本可以更新汇总、确认资源恢复，但不能补齐缺失的关联反馈。
        observation.interrupted = true;
      }
      if (round.outstanding && good) changed = true;
    }
    const bool tracking = round.Tracking(g->controlRevision);
    changed |= handleMemberDirectionMeasurementLocked(g, idx, update);
    if (validityMs != 0) {
      if (sourceTs <= 0 || sourceTs > nowMs || sourceTs < validity.sourceTsMs ||
          (good && sourceTs == validity.sourceTsMs)) {
        continue;
      }
      validity.sourceTsMs = sourceTs;
      const auto remainingMs = static_cast<int64_t>(validityMs) - (nowMs - sourceTs);
      validity.good = good && remainingMs > 0;
      validity.validUntil = validity.good
                                ? now + std::chrono::milliseconds(remainingMs)
                                : std::chrono::steady_clock::time_point{};
      checkAvailability = true;
      if (!validity.good) continue;
    } else {
      if (member.has_maintenance_status()) {
        if (sourceTs < validity.sourceTsMs) continue;
        if (isMemberMaintenanceBlocked(*g, idx) && validity.good != good) {
          g->limitsDirty = true;
          changed = true;
        }
      }
      validity.sourceTsMs = sourceTs;
      validity.good = good;
    }
    validity.sourceConnId = update.src_conn_id();
    validity.sourceTag = update.src_tag();
    validity.routeRevision = marked ? update.agc_feedback().route_revision() : 0;
    if ((tracking || marked) && !good) continue;
    if (hasRaw) {
      const bool valueChanged = !g->hasMemberMeasRaw[idx] || !sameValue(g->memberMeasRaw[idx], raw);
      if (valueChanged && ((!member.controllable() && g->memberIndexesByCommunicationTag.empty()) ||
                           isMemberMaintenanceBlocked(*g, idx))) {
        g->limitsDirty = true;
      }
      if (tracking && valueChanged && (!member.controllable() || isMemberMaintenanceBlocked(*g, idx))) {
        // 被动出力发生改变，沿用原目标重新计算可控份额。
        ++g->controlRevision;
      }
      changed |= valueChanged;
      g->memberMeasRaw[idx] = raw;
      g->hasMemberMeasRaw[idx] = true;
    }
  }
  if (checkAvailability && refreshMemberAvailabilityLocked(g)) return true;
  return changed;
}

void GroupManager::publishDefaultLimitPoints(const std::string &groupName, std::string_view trigger, LimitPointScope scope) {
  std::shared_ptr<std::mutex> publishMutex;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) return;
    publishMutex = it->second.limitPublishMutex;
  }
  std::lock_guard publishLock(*publishMutex);
  AGCProto::GroupConfig config;
  uint32_t connId = 0;
  ControlInput input;
  std::optional<Decimal> acceptedTotalKw;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.limitPublishMutex != publishMutex) {
      return;
    }
    config = it->second.config;
    connId = it->second.connId;
    refreshMemberAvailabilityLocked(&it->second);
    input.memberAvailable = it->second.memberAvailable;
    input.includePassiveMembersWithAvailability = it->second.memberIndexesByCommunicationTag.empty();
    copyMemberMeasurementsLocked(it->second, &input);
    copyMemberMaintenanceInputsLocked(it->second, &input);
    acceptedTotalKw = it->second.acceptedTotalKw;
    it->second.limitsDirty = false;
  }
  if (connId == 0) {
    return;
  }

  const auto defaultOutput = ComputeDefaultPointOutput(config, input);
  const auto blocks = ComputeDirectionBlockOutput(acceptedTotalKw, defaultOutput);
  const auto publishLimit = [&](AGCProto::DefaultPointKind kind, const Decimal &value, DataCenterProto::Quality quality) {
    const auto tag = defaultPointTag(kind);
    const auto status = dataCenter_.PublishDecimal(connId, std::string(tag), value.ToFixedString(), quality, 0);
    if (!status.ok()) {
      LOG_ERROR("AGC 发布默认点失败: group_name={}, tag={}, 触发来源={}, 原因={}", groupName, tag, trigger, status.error_message());
    }
  };
  // 成员变化只刷新动态上下限和闭锁，装机容量与理论限值继续沿用原有发布时机。
  if (scope == LimitPointScope::All) {
    const auto installedCapacityKw = ComputeInstalledCapacityKw(config);
    publishLimit(AGCProto::DEFAULT_POINT_KIND_INSTALLED_CAPACITY, installedCapacityKw, DataCenterProto::QUALITY_GOOD);
    publishLimit(AGCProto::DEFAULT_POINT_KIND_THEORETICAL_LOWER, defaultOutput.theoreticalLowerKw, DataCenterProto::QUALITY_GOOD);
    publishLimit(AGCProto::DEFAULT_POINT_KIND_THEORETICAL_UPPER, defaultOutput.theoreticalUpperKw, DataCenterProto::QUALITY_GOOD);
    LOG_DEBUG("AGC 控制组装机容量: group_name={}, 触发来源={}, capacity_kw={}", groupName, trigger, installedCapacityKw.ToFixedString());
  }
  publishLimit(AGCProto::DEFAULT_POINT_KIND_DYNAMIC_LOWER, defaultOutput.dynamicLowerKw, defaultOutput.dynamicQuality);
  publishLimit(AGCProto::DEFAULT_POINT_KIND_DYNAMIC_UPPER, defaultOutput.dynamicUpperKw, defaultOutput.dynamicQuality);
  LOG_DEBUG(
      "AGC 已发布默认限值点: group_name={}, 触发来源={}, 理论下限={}, 理论上限={}, 当前下限={}, 当前上限={}, 当前质量={}, 不可控成员数={}, 缺测不可控成员数={}",
      groupName,
      trigger,
      defaultOutput.theoreticalLowerKw.ToFixedString(),
      defaultOutput.theoreticalUpperKw.ToFixedString(),
      defaultOutput.dynamicLowerKw.ToFixedString(),
      defaultOutput.dynamicUpperKw.ToFixedString(),
      static_cast<int>(defaultOutput.dynamicQuality),
      defaultOutput.uncontrollableMemberCount,
      defaultOutput.missingUncontrollableMemberCount);
  LOG_DEBUG("AGC 重判增减闭锁: group_name={}, 触发来源={}, 已接受总目标_kw={}, 当前下限_kw={}, 当前上限_kw={}, 增闭锁={}, 减闭锁={}, 质量={}",
            groupName, trigger, acceptedTotalKw ? acceptedTotalKw->ToFixedString() : "未知",
            defaultOutput.dynamicLowerKw.ToFixedString(), defaultOutput.dynamicUpperKw.ToFixedString(),
            blocks.increaseBlocked, blocks.decreaseBlocked, static_cast<int>(blocks.quality));
  publishDirectionBlockPoints(groupName, connId, trigger, blocks);
}

void GroupManager::publishDirectionBlockPoints(const std::string &groupName, uint32_t connId, std::string_view trigger,
                                               const DirectionBlockOutput &output) {
  for (const auto kind : {AGCProto::DEFAULT_POINT_KIND_INCREASE_BLOCK,
                         AGCProto::DEFAULT_POINT_KIND_DECREASE_BLOCK}) {
    const auto tag = defaultPointTag(kind);
    const bool blocked = kind == AGCProto::DEFAULT_POINT_KIND_INCREASE_BLOCK
                             ? output.increaseBlocked : output.decreaseBlocked;
    DataCenterProto::PointValue value;
    value.set_bool_value(blocked);
    const auto status = dataCenter_.PublishValue(connId, std::string(tag), value, output.quality, 0);
    if (!status.ok()) {
      LOG_ERROR("AGC 发布增减闭锁遥信失败: group_name={}, tag={}, 闭锁={}, 质量={}, 触发来源={}, 原因={}",
                groupName, tag, blocked, static_cast<int>(output.quality), trigger, status.error_message());
    } else {
      LOG_DEBUG("AGC 已发布增减闭锁遥信: group_name={}, tag={}, 闭锁={}, 质量={}, 触发来源={}",
                groupName, tag, blocked, static_cast<int>(output.quality), trigger);
    }
  }
}

void GroupManager::publishCommandEchoPoint(
    uint32_t connId, const AGCProto::ValueSpec &commandSpec, const DataCenterProto::PointUpdate &update) {
  const auto commandEchoTag = defaultPointTag(AGCProto::DEFAULT_POINT_KIND_COMMAND_ECHO);
  Decimal value;
  if (!pointValueToDecimal(update.value(), &value)) {
    LOG_WARNING("AGC 发布调节返回值跳过: conn_id={}, tag={}, 原因=命令点值类型不支持", connId, commandEchoTag);
    return;
  }

  const auto echoValue = commandEchoEngineeringValue(commandSpec, value);
  if (!echoValue.has_value()) {
    LOG_WARNING("AGC 发布调节返回值跳过: conn_id={}, tag={}, 原因={}",
                connId, commandEchoTag,
                mskdsp::numeric::DecimalErrorMessage(echoValue.error()));
    return;
  }
  auto status = dataCenter_.PublishDecimal(connId, std::string(commandEchoTag), echoValue->ToFixedString(), update.quality(), update.ts_ms());
  if (!status.ok()) {
    LOG_ERROR("AGC 发布调节返回值失败: conn_id={}, tag={}, 原因={}", connId, commandEchoTag, status.error_message());
  } else {
    LOG_DEBUG(
        "AGC 已发布调节返回值: conn_id={}, tag={}, value={}, echo_kw={}, 质量={}, ts_ms={}",
        connId,
        commandEchoTag,
        value.ToFixedString(),
        echoValue->ToFixedString(),
        static_cast<int>(update.quality()),
        update.ts_ms());
  }
}

bool GroupManager::publishMemberSetpoints(const std::string &groupName,
                                          uint32_t connId,
                                          const AGCProto::GroupConfig &config,
                                          const ControlOutput &output,
                                          DataCenterProto::Quality quality,
                                          uint64_t expectedRevision,
                                          std::string_view trigger,
                                          bool *publishedAny,
                                          bool feedbackAdjustment) {
  const auto &memberPublish = output.memberPublish;
  const auto &memberTargetKw = output.memberTargetKw;
  const auto &memberPublishKw = feedbackAdjustment ? memberTargetKw : output.memberPublishKw;
  const auto refreshInterval = std::chrono::seconds(config.setpoint_refresh_interval_seconds());
  if (publishedAny != nullptr) {
    *publishedAny = false;
  }
  const auto memberCount = static_cast<size_t>(config.members_size());
  size_t publishedCount = 0;
  size_t skippedCount = 0;
  bool allSucceeded = true;
  bool cyclicCommandBlocked = false;
  PowerFeedbackRound nextRound;
  std::string roundId;
  const auto commandNow = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (!feedbackAdjustment && it != groupsByName_.end() && it->second.controlRevision == expectedRevision &&
        config.control_mode() == AGCProto::CONTROL_MODE_PI_EVENT) {
      // 即使全为同值，或发布中断，也要记住本次识别版本，禁止普通量测跨版本重派。
      it->second.stepCursor.controlRevision = expectedRevision;
      it->second.stepCursor.writePointRevision = output.writePointRevision;
    }
    if (it != groupsByName_.end() && isPeriodicAllocationMode(it->second.config) &&
        it->second.hasLastCommandPublishedAt) {
      const auto configuredSeconds = std::clamp(it->second.config.command_control_period_seconds(), 4.0, 30.0);
      cyclicCommandBlocked = commandNow - it->second.lastCommandPublishedAt <
                             std::chrono::duration<double>(configuredSeconds);
      if (cyclicCommandBlocked) {
        LOG_DEBUG("AGC 周期分配模式命令限频，保留最新目标待下次周期下发: group_name={}, command_period_seconds={}",
                  groupName,
                  configuredSeconds);
      }
    }
  }
  if (cyclicCommandBlocked) {
    return true;
  }

  DataCenterProto::BatchPublishRequest echoes;
  for (size_t i = 0; i < memberCount && i < memberPublish.size() && i < memberPublishKw.size(); ++i) {
    if (!memberPublish[i]) {
      continue;
    }
    const auto &member = config.members(static_cast<int>(i));
    if (!member.has_p_set() || !member.p_set().has_signal() || member.p_set().signal().tag().empty()) {
      continue;
    }

    const auto now = std::chrono::steady_clock::now();
    bool shouldPublish = false;
    bool refreshPublish = false;
    bool uniqueMeasurement = false;
    std::string echoTag;
    const bool delta = member.p_set().mode() == AGCProto::VALUE_MODE_DELTA;
    Decimal publishKw = memberPublishKw[i];
    PowerObservation observation;
    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING ||
          !it->second.functionEnabled || it->second.connId != connId) {
        LOG_DEBUG("AGC 中止发布过期成员设点: group_name={}, revision={}, trigger={}", groupName, expectedRevision, trigger);
        return false;
      }

      auto &runtime = it->second;
      if (runtime.controlRevision != expectedRevision || refreshMemberAvailabilityLocked(&runtime)) {
        // 本线程和并发限值刷新均可发现成员过期。停止余下控制写，但保留本轮已发出的命令回显。
        if (runtime.state != AGCProto::GROUP_STATE_RUNNING) return false;
        allSucceeded = false;
        break;
      }
      if ((!runtime.memberAvailable.empty() && !runtime.memberAvailable[i]) ||
          isMemberMaintenanceBlocked(runtime, i)) continue;
      if (i >= runtime.hasLastPublishedMemberSetpoint.size() ||
          i >= runtime.lastPublishedMemberSetpointKw.size() ||
          i >= runtime.lastMemberSetpointPublishedAt.size() ||
          i >= runtime.hasPublishedMemberTargetKw.size() ||
          i >= runtime.publishedMemberTargetKw.size() || i >= memberTargetKw.size()) {
        LOG_ERROR("AGC 成员设点发布缓存长度异常: group_name={}, member_index={}, 成员数={}", groupName, i, memberCount);
        allSucceeded = false;
        continue;
      }

      // 相邻两笔不同绝对目标可能都是 +10。按目标判重，增量不能低频重放。
      const bool hasPublished = runtime.hasLastPublishedMemberSetpoint[i] && runtime.hasPublishedMemberTargetKw[i];
      const bool valueChanged = !hasPublished || (delta
          ? !sameValue(runtime.publishedMemberTargetKw[i], memberTargetKw[i])
          : !sameValue(runtime.lastPublishedMemberSetpointKw[i], publishKw));
      // 只在正常发布时检查同值刷新，间隔与写后反馈观察期相互独立。
      refreshPublish = !valueChanged && !delta && !feedbackAdjustment && refreshInterval.count() > 0 &&
                       now - runtime.lastMemberSetpointPublishedAt[i] >= refreshInterval;
      shouldPublish = valueChanged || refreshPublish;
      if (shouldPublish) {
        if (i < runtime.memberCommandEchoTags.size()) echoTag = runtime.memberCommandEchoTags[i];
        const auto measurement = runtime.memberIndexesByMeasTag.find(member.p_meas().tag());
        uniqueMeasurement = measurement != runtime.memberIndexesByMeasTag.end() && measurement->second.size() == 1;
      }
      if (shouldPublish && delta && member.p_set().delta_base() == AGCProto::DELTA_BASE_LAST_TARGET) {
        // 发布失败时计算缓存可能已前移，重试仍从上次发布成功的绝对目标计算。
        const auto change = memberTargetKw[i].Subtract(hasPublished ? runtime.publishedMemberTargetKw[i] : Decimal{});
        if (!change) {
          LOG_ERROR("AGC 计算成员发布增量失败: group_name={}, member_name={}", groupName, member.member_name());
          allSucceeded = false;
          continue;
        }
        publishKw = *change;
      }
      if (shouldPublish && feedbackAdjustment && roundId.empty()) {
        if (!runtime.powerFeedback.Tracking(expectedRevision) ||
            runtime.powerFeedback.members.size() != memberCount) return false;
        nextRound = runtime.powerFeedback;
        nextRound.adjustmentUsed = true;
        nextRound.closed = false;
      }
      if (shouldPublish && !feedbackAdjustment && runtime.tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING) {
        const auto &validity = runtime.memberMeasurementValidity[i];
        if (validity.good && runtime.hasMemberMeasRaw[i] &&
            FreshPowerSample(validity.sourceTsMs, measurementNowMs(), member.measurement_validity_ms())) {
          if (auto value = engineeringValue(member.p_meas(), runtime.memberMeasRaw[i])) {
            observation.beforeKw = *value;
            observation.beforeAtMs = validity.sourceTsMs;
            observation.sourceConnId = validity.sourceConnId;
            observation.sourceTag = validity.sourceTag;
          }
        }
      }
    }

    if (!shouldPublish) {
      ++skippedCount;
      continue;
    }
    if (output.writePointRevision && !mskdsp::agc::WritePointsCurrent(output.writePointRevision)) {
      LOG_WARNING("AGC 写点或路由已变化，中止本轮剩余设点: group_name={}, 版本={}, 已发布={}",
                  groupName, output.writePointRevision, publishedCount);
      allSucceeded = false;
      break;
    }

    const auto &tag = member.p_set().signal().tag();
    if (roundId.empty()) {
      roundId = nextPowerRoundId(connId);
      if (!feedbackAdjustment) {
        nextRound.revision = expectedRevision;
        nextRound.writePointRevision = output.writePointRevision;
        nextRound.detectedStepKw = output.detectedStepKw;
        nextRound.desiredTotalKw = output.desiredTotalKw;
        nextRound.programmedTotalKw = output.actualTargetKw;
        nextRound.members.resize(memberCount);
      }
    }
    observation.token = std::format("{}-{}", roundId, i);
    observation.originalKw = feedbackAdjustment ? nextRound.members[i].originalKw : memberTargetKw[i];
    if (feedbackAdjustment) {
      // 补偿前后的量测必须来自同一路由，不能将重绑后的设备当作原设备恢复。
      observation.sourceConnId = nextRound.members[i].sourceConnId;
      observation.sourceTag = nextRound.members[i].sourceTag;
      observation.routeRevision = nextRound.members[i].routeRevision;
      observation.writeGrid = nextRound.members[i].writeGrid;
      observation.invalidWriteGrid = nextRound.members[i].invalidWriteGrid;
      observation.firstAdjustedKw = nextRound.members[i].firstAdjustedKw.value_or(memberTargetKw[i]);
      observation.adjustmentBaselineKw =
          nextRound.members[i].adjustmentBaselineKw.value_or(nextRound.members[i].observedKw);
      // 保留首次补偿已经生效的证据，新标识的采样时间和到位状态仍需独立确认。
      observation.adjustmentConfirmed = nextRound.members[i].adjustmentConfirmed;
    }
    DataCenterProto::AgcPowerDispatch dispatch;
    dispatch.set_token(observation.token);
    dispatch.set_measurement_tag(member.p_meas().tag());
    dispatch.set_absolute(!delta);
    if (uniqueMeasurement) {
      // 传递与 AGC 实测换算一致的有效参数。绝对写由 RTU 取实际编码值，增量不能直接与实测比较。
      const auto scale = numeric::Scale(member.p_meas());
      const auto offset = numeric::Offset(member.p_meas());
      if (scale && offset) {
        auto *target = dispatch.mutable_read_target();
        target->set_scale_decimal(scale->ToFixedString());
        target->set_offset_decimal(offset->ToFixedString());
        if (delta) target->set_absolute_target_kw_decimal(memberTargetKw[i].ToFixedString());
      }
    }
    const auto value = publishKw.ToFixedString();
    observation.sentAtMs = measurementNowMs();
    auto status = dataCenter_.PublishDecimal(connId, tag, value, quality, observation.sentAtMs, &dispatch);
    if (!status.ok()) {
      allSucceeded = false;
      LOG_ERROR("AGC 发布成员设点失败: group_name={}, member_name={}, tag={}, value_kw={}, trigger={}, 原因={}",
                groupName,
                member.member_name(),
                tag,
                value,
                trigger,
                status.error_message());
      continue;
    }
    const auto publishedAt = std::chrono::steady_clock::now();
    if (!echoTag.empty()) {
      auto *echo = echoes.add_points();
      echo->set_conn_id(connId);
      echo->set_tag(std::move(echoTag));
      echo->mutable_value()->set_decimal_value(value);
      echo->set_quality(quality);
      echo->set_ts_ms(observation.sentAtMs);
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      auto it = groupsByName_.find(groupName);
      if (it != groupsByName_.end() && it->second.state == AGCProto::GROUP_STATE_RUNNING &&
          it->second.controlRevision == expectedRevision && i < it->second.hasLastPublishedMemberSetpoint.size()) {
        if (feedbackAdjustment) {
          const auto change = memberTargetKw[i].Subtract(it->second.publishedMemberTargetKw[i]);
          if (change) {
            const auto adjusted = nextRound.programmedTotalKw.Add(*change);
            if (adjusted) nextRound.programmedTotalKw = *adjusted;
          }
          it->second.hasLastMemberTargetKw[i] = true;
          it->second.lastMemberTargetKw[i] = memberTargetKw[i];
          if (nextRound.members[i].observedAtMs > 0) --nextRound.received;
        } else {
          ++nextRound.published;
        }
        nextRound.members[i] = std::move(observation);
        it->second.hasLastPublishedMemberSetpoint[i] = true;
        it->second.lastPublishedMemberSetpointKw[i] = publishKw;
        it->second.lastMemberSetpointPublishedAt[i] = publishedAt;
        it->second.hasPublishedMemberTargetKw[i] = true;
        it->second.publishedMemberTargetKw[i] = memberTargetKw[i];
        if (i < it->second.memberDirectionRuntime.size() &&
            (member.has_increase_block_input() || member.has_decrease_block_input())) {
          it->second.memberDirectionRuntime[i].constraint.publishedTargetKw = memberTargetKw[i];
        }
        if (isPeriodicAllocationMode(it->second.config)) {
          it->second.hasLastCommandPublishedAt = true;
          it->second.lastCommandPublishedAt = publishedAt;
        }
      }
    }
    ++publishedCount;
    if (publishedAny != nullptr) {
      *publishedAny = true;
    }
    LOG_DEBUG("AGC 已发布成员设点: group_name={}, member_name={}, tag={}, value_kw={}, trigger={}, 低频刷新={}, 刷新间隔秒={}, 标识={}",
              groupName,
              member.member_name(),
              tag,
              value,
              trigger,
              refreshPublish,
              refreshInterval.count(),
              dispatch.token());
  }

  const auto recordFeedback = [&] {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING ||
        !it->second.functionEnabled || it->second.connId != connId) {
      echoes.Clear();
      allSucceeded = false;
      return;
    }
    if (it->second.controlRevision != expectedRevision) {
      allSucceeded = false;
      return;
    }
    nextRound.startedAt = std::chrono::steady_clock::now();
    nextRound.incomplete = !allSucceeded;
    if (!feedbackAdjustment) {
      if (allSucceeded && config.control_mode() == AGCProto::CONTROL_MODE_PI_EVENT) {
        it->second.stepCursor.Published(output);
      }
      const auto &previous = it->second.powerFeedback;
      nextRound.previouslyLinked = it->second.tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING &&
                                   !previous.Expired() && (previous.received != 0 || previous.adjustmentUsed ||
                                                          previous.previouslyLinked);
      const auto nowMs = measurementNowMs();
      for (size_t i = 0; i < memberCount; ++i) {
        if (nextRound.members[i].token.empty() && it->second.hasPublishedMemberTargetKw[i]) {
          nextRound.members[i].originalKw = it->second.publishedMemberTargetKw[i];
          nextRound.members[i].sentAtMs = nowMs;
          nextRound.members[i].sourceConnId = it->second.memberMeasurementValidity[i].sourceConnId;
          nextRound.members[i].sourceTag = it->second.memberMeasurementValidity[i].sourceTag;
        }
      }
    } else {
      nextRound.outstanding = false;
      for (size_t i = 0; i < memberCount; ++i) {
        if (!nextRound.members[i].token.empty() &&
            nextRound.members[i].originalKw != it->second.publishedMemberTargetKw[i]) {
          nextRound.outstanding = true;
          break;
        }
      }
    }
    LOG_INFO("AGC 有功设点发布结束: group_name={}, 轮次={}, 已发布={}, 发布完整={}, 触发来源={}, 耗时_ms={}",
             groupName, roundId, publishedCount, allSucceeded, trigger,
             std::chrono::duration_cast<std::chrono::milliseconds>(nextRound.startedAt - commandNow).count());
    it->second.powerFeedback = std::move(nextRound);
  };
  if (publishedCount != 0) recordFeedback();
  // 调用方持有本组输出锁，停止和换配置须等待本轮结束。控制写及反馈登记完成后再批量发布回显。
  if (!echoes.points().empty()) {
    const auto status = dataCenter_.PublishCommandEchoes(echoes);
    if (!status.ok()) {
      LOG_WARNING("AGC 单机命令回显发布未确认，保留原控制结果: 组名={}, 轮次={}, 回显数={}, 原因={}",
                  groupName, roundId, echoes.points_size(), status.error_message());
    } else {
      LOG_DEBUG("AGC 已发布单机命令回显: 组名={}, 轮次={}, 回显数={}", groupName, roundId, echoes.points_size());
    }
  }
  if (skippedCount > 0) {
    LOG_DEBUG("AGC 已跳过未变化成员设点: group_name={}, revision={}, 跳过数={}, 发布数={}, trigger={}",
              groupName,
              expectedRevision,
              skippedCount,
              publishedCount,
              trigger);
  }
  return allSucceeded;
}

bool GroupManager::handlePowerFeedbackTick(const std::string &groupName, bool telemetryOnly) {
  // 调用方持有本组输出锁。处理混合回填时只更新量测，不让每台逆变器各推进一次 PI。
  AGCProto::GroupConfig config;
  ControlInput input;
  uint32_t connId = 0;
  PowerFeedbackRound round;
  std::vector<Decimal> publishedKw;
  bool canAdjust = false;
  bool hasTarget = false;
  int64_t controlValidUntilMs = 0;
  size_t firstAllocationIndex = 0;
  auto quality = DataCenterProto::QUALITY_GOOD;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING) return true;
    auto &group = it->second;
    expirePowerFeedbackLocked(&group);
    auto &feedback = group.powerFeedback;
    const bool tracking = feedback.Tracking(group.controlRevision);
    if ((!tracking && !telemetryOnly) || refreshMemberAvailabilityLocked(&group)) return telemetryOnly;
    // 原有积分记忆保留，跟踪等待时间不计入下一次积分。
    if (tracking) group.lastControlTickAt = {};
    config = group.config;
    connId = group.connId;
    input.memberAvailable = group.memberAvailable;
    input.includePassiveMembersWithAvailability = group.memberIndexesByCommunicationTag.empty();
    copyMemberMeasurementsLocked(group, &input);
    copyMemberMaintenanceInputsLocked(group, &input);
    const bool current = feedback.revision == group.controlRevision && feedback.published != 0;
    hasTarget = current || group.hasLastDesiredTotalKw;
    round.desiredTotalKw = current ? feedback.desiredTotalKw : group.lastDesiredTotalKw;
    // 滚动总量允许显示上次实测，失效、缺测、异源时必须同时传递不确定品质，
    // 更不能把缺测按零出力解释或据此认为受限设备已恢复。
    const auto nowMs = measurementNowMs();
    constexpr auto windowMs = std::chrono::duration_cast<std::chrono::milliseconds>(kPowerControlEvidenceWindow).count();
    controlValidUntilMs = nowMs + windowMs;
    for (size_t i = 0; i < group.memberMeasurementValidity.size(); ++i) {
      const auto &member = config.members(static_cast<int>(i));
      if (member.controllable() ? (!input.memberAvailable.empty() && !input.memberAvailable[i])
                                : !input.includePassiveMembersWithAvailability) continue;
      const auto &validity = group.memberMeasurementValidity[i];
      const auto *sample = current && i < feedback.members.size() ? &feedback.members[i] : nullptr;
      if (!validity.good || !group.hasMemberMeasRaw[i] ||
          !FreshPowerTotalSample(validity.sourceTsMs, nowMs, member.measurement_validity_ms()) ||
          (sample && sample->sourceConnId != 0 &&
           (sample->sourceConnId != validity.sourceConnId || sample->sourceTag != validity.sourceTag ||
            (sample->routeRevision && validity.routeRevision && sample->routeRevision != validity.routeRevision)))) {
        quality = DataCenterProto::QUALITY_UNCERTAIN;
        break;
      }
      const auto validityMs = member.measurement_validity_ms();
      const auto ageLimitMs = validityMs == 0 ? windowMs : std::min<int64_t>(validityMs, windowMs);
      controlValidUntilMs = std::min(controlValidUntilMs, validity.sourceTsMs + ageLimitMs);
    }
    // 30～120 秒的样本只用于滚动显示，不得拿来增加或撤回补偿。
    canAdjust = tracking && !telemetryOnly && quality == DataCenterProto::QUALITY_GOOD &&
                nowMs < controlValidUntilMs && feedback.CanAdjust() &&
                (!feedback.writePointRevision || mskdsp::agc::WritePointsCurrent(feedback.writePointRevision));
    if (canAdjust) {
      round = feedback;
      firstAllocationIndex = group.nextPowerAllocationIndex;
      publishedKw = group.publishedMemberTargetKw;
      input.controlProfile = group.controlProfile;
      input.controlPeriodSeconds = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - feedback.startedAt).count();
      copyMemberDirectionInputsLocked(group, &input);
    }
  }

  const auto total = MeasureGroupPowerKw(config, input);
  if (!total) return true;
  const auto error = round.desiredTotalKw.Subtract(*total);
  if (!error) {
    LOG_ERROR("AGC 计算写后有功偏差失败: group_name={}, 原因={}", groupName,
              mskdsp::numeric::DecimalErrorMessage(error.error()));
    return true;
  }
  const auto publish = [&](const std::string &tag, const Decimal &value) {
    if (tag.empty()) return;
    const auto status = dataCenter_.PublishDecimal(connId, tag, value.ToFixedString(), quality, 0);
    if (!status.ok()) {
      LOG_ERROR("AGC 发布有功反馈汇总失败: group_name={}, tag={}, 原因={}", groupName, tag, status.error_message());
    }
  };
  publish(config.outputs().p_total_meas().tag(), *total);
  if (hasTarget) publish(config.outputs().p_total_error().tag(), *error);
  // 汇总发布也可能耗时，控制前再次核对整组最早失效时刻。
  if (!canAdjust || measurementNowMs() >= controlValidUntilMs) return true;

  auto plan = PlanPowerAdjustment(config, input, round, publishedKw, *total, measurementNowMs(), weightedStrategy_,
                                  firstAllocationIndex);
  if (!plan) {
    LOG_DEBUG("AGC 保持已发布设点: group_name={}, 目标_kw={}, 实测_kw={}, 偏差_kw={}, 已调整={}",
              groupName, round.desiredTotalKw.ToFixedString(), total->ToFixedString(), error->ToFixedString(),
              round.adjustmentUsed);
    return true;
  }
  ControlOutput adjustment;
  adjustment.writePointRevision = round.writePointRevision;
  adjustment.memberPublish = std::move(plan->publish);
  adjustment.memberTargetKw = std::move(plan->targetsKw);
  bool publishedAny = false;
  const auto reason = round.adjustmentUsed ? "撤回有功临时补偿" : "按实测余量补偿有功偏差";
  const bool complete = publishMemberSetpoints(groupName, connId, config, adjustment, DataCenterProto::QUALITY_GOOD,
                                               round.revision, reason, &publishedAny, true);
  Decimal actualTarget;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.controlRevision != round.revision) return true;
    auto &feedback = it->second.powerFeedback;
    if (!complete) feedback.incomplete = true;
    if (!publishedAny) return true;
    if (plan->nextAllocationIndex) it->second.nextPowerAllocationIndex = *plan->nextAllocationIndex;
    actualTarget = feedback.programmedTotalKw;
  }
  publish(config.outputs().p_total_target().tag(), actualTarget);
  LOG_INFO("AGC 已发布反馈调节设点: group_name={}, 原因={}, 总目标_kw={}, 本轮设定和_kw={}, 实测_kw={}, 偏差_kw={}",
           groupName, reason, round.desiredTotalKw.ToFixedString(), actualTarget.ToFixedString(),
           total->ToFixedString(), error->ToFixedString());
  return true;
}

void GroupManager::controlTick(const std::string &groupName, bool *retryMemberControlSnapshot, bool telemetryOnly) {
  std::shared_ptr<std::mutex> outputMutex;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return;
    }
    outputMutex = it->second.outputMutex;
  }
  if (!outputMutex) {
    return;
  }
  std::unique_lock<std::mutex> outputLock(*outputMutex);
  if (handlePowerFeedbackTick(groupName, telemetryOnly)) return;
  if (!primeMemberControlInputs(groupName)) {
    if (retryMemberControlSnapshot != nullptr) *retryMemberControlSnapshot = true;
    return;
  }

  AGCProto::GroupConfig config;
  uint32_t connId = 0;
  bool functionEnabled = true;
  bool stableDeltaTarget = false;
  bool tuning = false;
  WriteStepCursor stepCursor;
  ControlInput input;
  uint64_t controlRevision = 0;
  uint64_t commandRevision = 0;

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return;
    }
    if (it->second.state != AGCProto::GROUP_STATE_RUNNING) {
      return;
    }

    config = it->second.config;
    connId = it->second.connId;
    functionEnabled = it->second.functionEnabled;
    refreshMemberAvailabilityLocked(&it->second);
    controlRevision = it->second.controlRevision;
    commandRevision = it->second.commandRevision;
    stepCursor = it->second.stepCursor;
    input.hasCmdRaw = it->second.hasCmdRaw;
    input.cmdRaw = it->second.cmdRaw;
    input.baseRawByTag = it->second.baseRawByTag;
    input.memberAvailable = it->second.memberAvailable;
    input.includePassiveMembersWithAvailability = it->second.memberIndexesByCommunicationTag.empty();
    copyMemberMeasurementsLocked(it->second, &input);
    copyMemberMaintenanceInputsLocked(it->second, &input);
    input.periodicReductionBaselineKw = it->second.periodicReductionBaselineKw;
    copyMemberDirectionInputsLocked(it->second, &input);
    input.hasLastMemberTargetKw = it->second.hasLastMemberTargetKw;
    input.lastMemberTargetKw = it->second.lastMemberTargetKw;
    input.hasLastDesiredTotalKw = it->second.hasLastDesiredTotalKw;
    input.lastDesiredTotalKw = it->second.lastDesiredTotalKw;
    input.controlProfile = it->second.controlProfile;
    input.integralMemoryKw = it->second.integralMemoryKw;
    input.enableFeedbackCorrection = !isPeriodicAllocationMode(config);
    stableDeltaTarget = config.p_cmd().mode() == AGCProto::VALUE_MODE_DELTA &&
                        (it->second.hasDirectResolvedDesiredTotalKw ||
                         !input.memberAvailable.empty() || !input.memberMaintenanceBlocked.empty() ||
                         !input.memberDirectionConstraints.empty() ||
                         (isPeriodicAllocationMode(config) && config.p_cmd().delta_base() == AGCProto::DELTA_BASE_LAST_TARGET));
    if (stableDeltaTarget && it->second.hasDirectResolvedDesiredTotalKw &&
        it->second.directResolvedCommandRevision == it->second.commandRevision) {
      input.hasDesiredTotalOverride = true;
      input.desiredTotalOverrideKw = it->second.directResolvedDesiredTotalKw;
    }
    const auto now = std::chrono::steady_clock::now();
    if (it->second.lastControlTickAt.time_since_epoch().count() > 0) {
      input.controlPeriodSeconds = std::clamp(
          std::chrono::duration_cast<std::chrono::duration<double>>(now - it->second.lastControlTickAt).count(), 0.05, 30.0);
    }
    it->second.lastControlTickAt = now;
    bool hasComparableMeasurement = false;
    bool allMembersDeclining = true;
    bool hasMeasurement = false;
    bool allMembersNearZero = true;
    for (int i = 0; i < config.members_size(); ++i) {
      const auto &member = config.members(i);
      if (!member.controllable() || (!input.memberAvailable.empty() && !input.memberAvailable[static_cast<size_t>(i)]) ||
          isMemberMaintenanceBlocked(it->second, static_cast<size_t>(i)) ||
          static_cast<size_t>(i) >= it->second.memberMeasRaw.size() ||
          static_cast<size_t>(i) >= it->second.hasMemberMeasRaw.size() || !it->second.hasMemberMeasRaw[static_cast<size_t>(i)]) {
        continue;
      }
      auto measuredKw = engineeringValue(
          member.p_meas(), it->second.memberMeasRaw[static_cast<size_t>(i)]);
      auto capacity = numeric::Capacity(member);
      auto nearZeroRatio = Decimal::Parse("0.05");
      auto nearZeroMinimum = Decimal::FromInt64(1);
      if (!measuredKw.has_value() || !capacity.has_value() ||
          !nearZeroRatio.has_value() || !nearZeroMinimum.has_value()) {
        LOG_WARNING("AGC 资源下降检测跳过无效十进制参数: group_name={}, member_name={}",
                    groupName, member.member_name());
        continue;
      }
      auto capacityThreshold = capacity->Multiply(*nearZeroRatio);
      if (!capacityThreshold.has_value()) {
        continue;
      }
      const auto nearZeroThreshold = *capacityThreshold > *nearZeroMinimum
                                         ? *capacityThreshold
                                         : *nearZeroMinimum;
      hasMeasurement = true;
      allMembersNearZero = allMembersNearZero && *measuredKw <= nearZeroThreshold;
      if (static_cast<size_t>(i) < it->second.hasLastControlMemberMeasKw.size() &&
          it->second.hasLastControlMemberMeasKw[static_cast<size_t>(i)]) {
        hasComparableMeasurement = true;
        auto declineThreshold = Decimal::Parse("0.5");
        auto comparison = declineThreshold.has_value()
                              ? it->second.lastControlMemberMeasKw[static_cast<size_t>(i)].Subtract(*declineThreshold)
                              : std::expected<Decimal, numeric::DecimalError>(
                                    std::unexpected(declineThreshold.error()));
        if (!comparison.has_value() || *measuredKw > *comparison) {
          allMembersDeclining = false;
        }
      } else {
        allMembersDeclining = false;
      }
      if (static_cast<size_t>(i) < it->second.lastControlMemberMeasKw.size()) {
        it->second.lastControlMemberMeasKw[static_cast<size_t>(i)] = *measuredKw;
        it->second.hasLastControlMemberMeasKw[static_cast<size_t>(i)] = true;
      }
    }
    input.integralEnabled = !(hasMeasurement &&
                              ((hasComparableMeasurement && allMembersDeclining) || allMembersNearZero));
    if (!input.integralEnabled) {
      LOG_DEBUG("AGC 暂停积分修正: group_name={}, 原因=检测到全体成员共同下降或接近零出力，疑似光照资源下降", groupName);
    }
    if (it->second.tuningStatus.state() == AGCProto::TUNING_STATE_RUNNING) {
      tuning = true;
      input.controlProfile = it->second.tuningStatus.candidate_profile();
      input.hasDesiredTotalOverride = true;
      auto tuningTarget = numeric::Configured(
          it->second.tuningStatus.current_target_kw_decimal(),
          it->second.tuningStatus.current_target_kw());
      if (tuningTarget.has_value()) {
        input.desiredTotalOverrideKw = *tuningTarget;
      } else {
        input.hasDesiredTotalOverride = false;
      }
    }
  }

  if (connId == 0) {
    return;
  }
  const auto quality = DataCenterProto::QUALITY_GOOD;
  Decimal totalMeasKw;
  if (const auto totalMeasPublishKw = ComputeTotalMeasKw(config, input, &totalMeasKw)) {
    auto status = dataCenter_.PublishDecimal(connId, config.outputs().p_total_meas().tag(), totalMeasPublishKw->ToFixedString(), quality, 0);
    if (!status.ok()) {
      LOG_ERROR(
          "AGC 发布总实时测量值失败: group_name={}, conn_id={}, tag={}, total_meas_kw={}, 原因={}",
          groupName,
          connId,
          config.outputs().p_total_meas().tag(),
          totalMeasKw.ToFixedString(),
          status.error_message());
    } else {
      LOG_DEBUG(
          "AGC 已发布总实时测量值: group_name={}, conn_id={}, tag={}, total_meas_kw={}, publish_kw={}",
          groupName,
          connId,
          config.outputs().p_total_meas().tag(),
          totalMeasKw.ToFixedString(),
          totalMeasPublishKw->ToFixedString());
    }
  }
  publishDefaultLimitPoints(groupName, isPeriodicAllocationMode(config) ? "周期分配" : "事件触发");

  if (!functionEnabled) {
    LOG_DEBUG("AGC 跳过控制输出: group_name={}, 原因=AGC 功能未投入", groupName);
    return;
  }

  auto outputOpt = ComputeControlOutput(config, input, weightedStrategy_);
  if (!outputOpt) {
    return;
  }
  auto &output = *outputOpt;
  if (!tuning && config.control_mode() == AGCProto::CONTROL_MODE_PI_EVENT) {
    ApplyAutomaticSteps(connId, config, input, stepCursor, output);
    // 不能在旧目标的普通量测刷新时，用新绑定重新派发或转回连续设点。
    if (stepCursor.controlRevision != 0 && stepCursor.controlRevision == controlRevision &&
        stepCursor.writePointRevision != output.writePointRevision) {
      LOG_DEBUG("AGC 写点识别结果已变化，等待新指令或控制条件变化: group_name={}", groupName);
      return;
    }
  }

  if (stableDeltaTarget && !input.hasDesiredTotalOverride) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it != groupsByName_.end() && it->second.state == AGCProto::GROUP_STATE_RUNNING &&
        it->second.commandRevision == commandRevision && it->second.controlRevision == controlRevision) {
      it->second.directResolvedCommandRevision = commandRevision;
      it->second.directResolvedDesiredTotalKw = output.desiredTotalKw;
      it->second.hasDirectResolvedDesiredTotalKw = true;
      LOG_DEBUG("AGC 周期分配已固定增量命令解析目标: group_name={}, command_revision={}, desired_total_kw={}",
                groupName,
                commandRevision,
                output.desiredTotalKw.ToFixedString());
    }
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.state != AGCProto::GROUP_STATE_RUNNING ||
        !it->second.functionEnabled || it->second.controlRevision != controlRevision) {
      LOG_DEBUG("AGC 丢弃已过期控制计算结果: group_name={}, revision={}", groupName, controlRevision);
      return;
    }
    if (!it->second.periodicReductionBaselineKw) {
      it->second.periodicReductionBaselineKw = output.periodicReductionBaselineKw;
    }
  }

  if (config.has_outputs()) {
    const auto &o = config.outputs();
    if (output.publishTotalTarget) {
      (void)dataCenter_.PublishDecimal(connId, o.p_total_target().tag(), output.actualTargetKw.ToFixedString(), quality, 0);
    }
    if (output.publishTotalError) {
      (void)dataCenter_.PublishDecimal(connId, o.p_total_error().tag(), output.totalErrorKw.ToFixedString(), quality, 0);
    }
  }

  bool publishedAny = false;
  (void)publishMemberSetpoints(groupName,
                               connId,
                               config,
                               output,
                               quality,
                               controlRevision,
                               isPeriodicAllocationMode(config) ? "周期分配" : "事件触发",
                               &publishedAny);

  // 下发后更新状态（尽力而为）。
  bool shouldLogUnallocated = false;
  const auto unallocatedKw = output.unallocatedKw;
  const auto targetControllableKw = output.targetControllableKw;
  const auto passiveKw = output.passiveKw;
  const auto desiredTotalKw = output.desiredTotalKw;
  const auto actualTargetKw = output.actualTargetKw;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return;
    }

    if (it->second.state != AGCProto::GROUP_STATE_RUNNING || it->second.controlRevision != controlRevision) {
      LOG_DEBUG("AGC 跳过过期控制状态写回: group_name={}, revision={}", groupName, controlRevision);
      return;
    }

    // 事件触发模式在每轮计算后更新积分和上一轮目标；周期分配仅在实际下发成员命令后更新应用目标。
    if (!isPeriodicAllocationMode(config) || publishedAny) {
      it->second.hasLastDesiredTotalKw = output.hasLastDesiredTotalKw;
      it->second.lastDesiredTotalKw = output.nextLastDesiredTotalKw;
      it->second.hasLastMemberTargetKw = output.hasLastMemberTargetKw;
      it->second.lastMemberTargetKw = output.nextLastMemberTargetKw;
      if (!isPeriodicAllocationMode(config)) {
        it->second.integralMemoryKw = output.nextIntegralMemoryKw;
      }
    }

    if (!unallocatedKw.IsZero()) {
      if (!it->second.hasLastUnallocatedKw || unallocatedKw != it->second.lastUnallocatedKw) {
        shouldLogUnallocated = true;
        it->second.hasLastUnallocatedKw = true;
        it->second.lastUnallocatedKw = unallocatedKw;
      }
    } else {
      it->second.hasLastUnallocatedKw = false;
      it->second.lastUnallocatedKw = Decimal{};
    }
  }

  if (shouldLogUnallocated) {
    LOG_WARNING(
        "AGC 分配受限: group_name={}, unallocated_kw={}, target_controllable_kw={}, passive_kw={}, desired_total_kw={}, actual_target_kw={}",
        groupName,
        unallocatedKw.ToFixedString(),
        targetControllableKw.ToFixedString(),
        passiveKw.ToFixedString(),
        desiredTotalKw.ToFixedString(),
        actualTargetKw.ToFixedString());
  }
}

grpc::Status GroupManager::GetControlProfile(
    const std::string &groupName, AGCProto::GroupControlProfile *out) const {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end()) {
    return makeNotFound(groupName);
  }
  *out = makeDefaultControlProfileLocked(it->second);
  return grpc::Status::OK;
}

grpc::Status GroupManager::ConfirmControlProfile(
    const AGCProto::GroupControlProfile &profile, AGCProto::GroupControlProfile *out) {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  auto status = validateGroupName(profile.group_name());
  if (!status.ok()) {
    return status;
  }

  AGCProto::ControlProfilesConfig validation;
  *validation.add_profiles() = profile;
  status = ValidateControlProfilesConfig(validation);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  auto groupIt = groupsByName_.find(profile.group_name());
  if (groupIt == groupsByName_.end()) {
    return makeNotFound(profile.group_name());
  }
  if (groupIt->second.state == AGCProto::GROUP_STATE_RUNNING) {
    return makePreconditionFailed("确认固定控制参数前请先停止控制组");
  }

  std::unordered_set<std::string> controllableNames;
  for (const auto &member : groupIt->second.config.members()) {
    if (member.controllable()) {
      controllableNames.emplace(member.member_name());
    }
  }
  if (profile.members_size() != static_cast<int>(controllableNames.size())) {
    return makeInvalid("固定控制参数必须覆盖当前控制组全部可控成员");
  }
  std::unordered_set<std::string> profileNames;
  for (const auto &member : profile.members()) {
    if (!controllableNames.contains(member.member_name()) || !profileNames.emplace(member.member_name()).second) {
      return makeInvalid(std::format("固定控制参数成员与当前控制组不匹配: member_name={}", member.member_name()));
    }
  }

  const auto oldProfileIt = controlProfilesByGroup_.find(profile.group_name());
  const bool hadOldProfile = oldProfileIt != controlProfilesByGroup_.end();
  const auto oldRuntimeProfile = groupIt->second.controlProfile;
  const auto oldProfile = !hadOldProfile
                              ? AGCProto::GroupControlProfile{}
                              : oldProfileIt->second;
  auto confirmed = profile;
  confirmed.set_group_name(profile.group_name());
  confirmed.set_version(oldProfile.version() + 1);
  confirmed.set_confirmed_at_ms(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()));
  for (auto &member : *confirmed.mutable_members()) {
    member.set_version(confirmed.version());
    member.set_confirmed_at_ms(confirmed.confirmed_at_ms());
  }
  controlProfilesByGroup_[profile.group_name()] = confirmed;
  groupIt->second.controlProfile = makeDefaultControlProfileLocked(groupIt->second);
  std::fill(groupIt->second.integralMemoryKw.begin(), groupIt->second.integralMemoryKw.end(), Decimal{});

  status = saveControlProfilesLocked();
  if (!status.ok()) {
    if (!hadOldProfile) {
      controlProfilesByGroup_.erase(profile.group_name());
    } else {
      controlProfilesByGroup_[profile.group_name()] = oldProfile;
    }
    groupIt->second.controlProfile = oldRuntimeProfile;
    return status;
  }
  *out = groupIt->second.controlProfile;
  LOG_INFO("AGC 已确认并保存固定控制参数: group_name={}, version={}, 成员数={}",
           profile.group_name(), confirmed.version(), confirmed.members_size());
  return grpc::Status::OK;
}

grpc::Status GroupManager::StartTuning(
    const AGCProto::StartTuningRequest &request, AGCProto::TuningStatus *out) {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  auto status = validateGroupName(request.group_name());
  if (!status.ok()) {
    return status;
  }
  if (!request.has_config()) {
    return makeInvalid("调试配置不能为空");
  }
  status = validateTuningConfig(request.config());
  if (!status.ok()) {
    return status;
  }

  std::unique_lock<std::mutex> lock(mu_);
  auto it = groupsByName_.find(request.group_name());
  if (it == groupsByName_.end()) {
    return makeNotFound(request.group_name());
  }
  if (it->second.state == AGCProto::GROUP_STATE_RUNNING) {
    return makePreconditionFailed("启动调试前请先停止正式控制组");
  }
  status = checkStartPreconditionsLocked(it->second);
  if (!status.ok()) {
    return status;
  }
  if (!it->second.memberAvailable.empty() || !it->second.maintenanceInputByTag.empty()) {
    // 停止态没有实时订阅，启动调试前读取带源时间戳的参与条件快照。
    const auto connId = it->second.connId;
    const auto configSnapshot = it->second.config.SerializeAsString();
    const auto revision = it->second.controlRevision;
    std::vector<std::string> availabilityTags;
    for (const auto &[tag, indexes] : it->second.memberIndexesByCommunicationTag) availabilityTags.push_back(tag);
    for (const auto &[tag, index] : it->second.maintenanceInputByTag) availabilityTags.push_back(tag);
    for (const auto &member : it->second.config.members()) {
      if (member.measurement_validity_ms() != 0) availabilityTags.push_back(member.p_meas().tag());
    }
    lock.unlock();
    DataCenterProto::GetLatestResponse snapshot;
    status = dataCenter_.GetLatest(connId, availabilityTags, &snapshot);
    lock.lock();
    it = groupsByName_.find(request.group_name());
    if (it == groupsByName_.end()) return makeNotFound(request.group_name());
    if (!status.ok() || it->second.state != AGCProto::GROUP_STATE_STOPPED ||
        it->second.controlRevision != revision || it->second.config.SerializeAsString() != configSnapshot) {
      return makePreconditionFailed("成员参与条件读取失败或控制组已变化，请重新开始调试");
    }
    std::fill(it->second.memberMaintenanceRuntime.begin(), it->second.memberMaintenanceRuntime.end(),
              GroupRuntime::MemberMaintenanceRuntime{});
    for (const auto &update : snapshot.updates()) handleUpdateLocked(&it->second, update);
    refreshMemberAvailabilityLocked(&it->second);
    for (int index = 0; index < it->second.config.members_size(); ++index) {
      if (!it->second.config.members(index).controllable()) continue;
      const auto memberIndex = static_cast<size_t>(index);
      if (!it->second.memberAvailable.empty() && !it->second.memberAvailable[memberIndex]) {
        return makePreconditionFailed("存在通信或有功量测无效的可控成员，不能开始自动调试");
      }
      if (isMemberMaintenanceBlocked(it->second, memberIndex)) {
        return makePreconditionFailed("存在检修或检修状态无效的可控成员，不能开始自动调试");
      }
    }
  }
  const auto installedCapacityKw = ComputeInstalledCapacityKw(it->second.config);
  auto targetLower = numeric::TuningLower(request.config());
  auto targetUpper = numeric::TuningUpper(request.config());
  auto tolerance = numeric::TuningTolerance(request.config());
  auto toleranceRatio = Decimal::Parse("0.003");
  auto maximumFixedTolerance = Decimal::FromInt64(300);
  if (!targetLower.has_value() || !targetUpper.has_value() ||
      !tolerance.has_value() || !toleranceRatio.has_value() ||
      !maximumFixedTolerance.has_value()) {
    return makeInvalid("调试十进制配置解析失败");
  }
  auto capacityTolerance = installedCapacityKw.Multiply(*toleranceRatio);
  if (!capacityTolerance.has_value()) {
    return makeInvalid("调试精度上限计算溢出");
  }
  const auto maximumToleranceKw = *capacityTolerance < *maximumFixedTolerance
                                      ? *capacityTolerance
                                      : *maximumFixedTolerance;
  if (*targetLower < numeric::Zero() || *targetUpper > installedCapacityKw) {
    return makeInvalid("调试目标范围必须落在控制组装机容量范围内");
  }
  if (*tolerance > maximumToleranceKw) {
    return makeInvalid(std::format("调试总量精度不能超过 300kW 或装机容量 0.3%% 中的较小值: 最大允许={}kW", maximumToleranceKw.ToFixedString()));
  }
  if (it->second.tuningStatus.state() == AGCProto::TUNING_STATE_RUNNING) {
    return makePreconditionFailed("该控制组已有调试任务在运行");
  }
  if (it->second.tuningThread.joinable() || it->second.controlThread.joinable() || it->second.dcSubscribeThread.joinable()) {
    return makePreconditionFailed("上一次调试任务尚未完成线程清理，请先停止调试任务");
  }

  const auto groupName = request.group_name();
  it->second.tuningConfig = request.config();
  it->second.state = AGCProto::GROUP_STATE_RUNNING;
  it->second.tuningStatus.Clear();
  it->second.tuningStatus.set_group_name(groupName);
  it->second.tuningStatus.set_state(AGCProto::TUNING_STATE_RUNNING);
  it->second.tuningStatus.set_direction(AGCProto::TUNING_DIRECTION_UP);
  it->second.tuningStatus.set_started_at_ms(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()));
  it->second.tuningStatus.set_current_target_kw_decimal(targetUpper->ToFixedString());
  it->second.tuningStatus.set_current_target_kw(numeric::ToLegacyDouble(*targetUpper));
  *it->second.tuningStatus.mutable_candidate_profile() = makeDefaultControlProfileLocked(it->second);
  it->second.tuningPhaseStartedAt = std::chrono::steady_clock::now();
  it->second.tuningTaskStartedAt = it->second.tuningPhaseStartedAt;
  it->second.tuningEnteredRangeAt = {};
  it->second.tuningInRange = false;
  const auto availableBeforeStart = it->second.memberAvailable;
  const auto maintenanceBeforeStart = it->second.memberMaintenanceRuntime;
  const auto healthyBeforeStart = it->second.memberCommunicationHealthy;
  const auto sourceTsBeforeStart = it->second.memberCommunicationSourceTs;
  const auto receivedBeforeStart = it->second.memberCommunicationReceivedAt;
  const auto measurementsBeforeStart = it->second.memberMeasRaw;
  const auto measurementValidityBeforeStart = it->second.memberMeasurementValidity;
  startThreadsLocked(groupName, &it->second);
  it->second.memberAvailable = availableBeforeStart;
  it->second.memberMaintenanceRuntime = maintenanceBeforeStart;
  it->second.memberCommunicationHealthy = healthyBeforeStart;
  it->second.memberCommunicationSourceTs = sourceTsBeforeStart;
  it->second.memberCommunicationReceivedAt = receivedBeforeStart;
  for (int index = 0; index < it->second.config.members_size(); ++index) {
    if (it->second.config.members(index).measurement_validity_ms() == 0) continue;
    it->second.hasMemberMeasRaw[index] = true;
    it->second.memberMeasRaw[index] = measurementsBeforeStart[index];
    it->second.memberMeasurementValidity[index] = measurementValidityBeforeStart[index];
  }
  auto tuningOutputMutex = it->second.outputMutex;
  it->second.tuningThread = ModuleManager::StartModuleThread(
      AGCLibInfo.LIB_NAME,
      [this, groupName, tuningOutputMutex](std::stop_token st) {
        while (!st.stop_requested()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
          if (st.stop_requested()) {
            break;
          }
          std::unique_lock<std::mutex> outputLock;
          if (tuningOutputMutex) {
            outputLock = std::unique_lock<std::mutex>(*tuningOutputMutex);
          }
          bool finish = false;
          {
            std::lock_guard<std::mutex> stateLock(mu_);
            auto groupIt = groupsByName_.find(groupName);
            if (groupIt == groupsByName_.end() || groupIt->second.tuningStatus.state() != AGCProto::TUNING_STATE_RUNNING) {
              break;
            }
            auto &group = groupIt->second;
            auto failTuningForDecimalError =
                [&](std::string_view stage, numeric::DecimalError error) {
                  const auto message = std::format(
                      "自动调试十进制计算失败: 阶段={}, 原因={}", stage,
                      mskdsp::numeric::DecimalErrorMessage(error));
                  group.tuningStatus.set_state(AGCProto::TUNING_STATE_FAILED);
                  group.tuningStatus.set_last_error(message);
                  group.state = AGCProto::GROUP_STATE_STOPPED;
                  ++group.controlRevision;
                  finish = true;
                  if (group.dcSubscribeThread.joinable()) {
                    group.dcSubscribeThread.request_stop();
                  }
                  if (group.controlThread.joinable()) {
                    group.controlThread.request_stop();
                  }
                  if (group.controlTrigger) {
                    group.controlTrigger->signal.release();
                  }
                  LOG_ERROR("AGC {}: group_name={}", message, groupName);
                };
            const auto now = std::chrono::steady_clock::now();
            const auto elapsedSeconds = std::chrono::duration_cast<std::chrono::duration<double>>(now - group.tuningPhaseStartedAt).count();
            const auto totalElapsedSeconds = std::chrono::duration_cast<std::chrono::duration<double>>(
                now - group.tuningTaskStartedAt).count();
            Decimal totalMeasKw;
            bool measurementFailed = false;
            for (int i = 0; i < group.config.members_size(); ++i) {
              if (static_cast<size_t>(i) >= group.memberMeasRaw.size() ||
                  static_cast<size_t>(i) >= group.hasMemberMeasRaw.size() || !group.hasMemberMeasRaw[static_cast<size_t>(i)]) {
                continue;
              }
              auto measured = engineeringValue(
                  group.config.members(i).p_meas(),
                  group.memberMeasRaw[static_cast<size_t>(i)]);
              if (!measured.has_value()) {
                failTuningForDecimalError("换算成员量测", measured.error());
                measurementFailed = true;
                break;
              }
              auto nextTotal = totalMeasKw.Add(*measured);
              if (!nextTotal.has_value()) {
                failTuningForDecimalError("汇总成员量测", nextTotal.error());
                measurementFailed = true;
                break;
              }
              totalMeasKw = *nextTotal;
            }
            if (measurementFailed) {
              continue;
            }
            if (!group.tuningInitialCaptured) {
              group.tuningPhaseInitialMeasKw.assign(group.memberMeasRaw.size(), Decimal{});
              bool initialMeasurementFailed = false;
              for (int i = 0; i < group.config.members_size(); ++i) {
                if (static_cast<size_t>(i) < group.memberMeasRaw.size() &&
                    static_cast<size_t>(i) < group.hasMemberMeasRaw.size() && group.hasMemberMeasRaw[static_cast<size_t>(i)]) {
                  auto measured = engineeringValue(
                      group.config.members(i).p_meas(),
                      group.memberMeasRaw[static_cast<size_t>(i)]);
                  if (!measured.has_value()) {
                    failTuningForDecimalError("记录调试初始量测",
                                              measured.error());
                    initialMeasurementFailed = true;
                    break;
                  }
                  group.tuningPhaseInitialMeasKw[static_cast<size_t>(i)] = *measured;
                }
              }
              if (initialMeasurementFailed) {
                continue;
              }
              group.tuningInitialCaptured = true;
              group.tuningPreviousTargetKw = totalMeasKw;
            }
            group.tuningStatus.set_current_total_meas_kw_decimal(totalMeasKw.ToFixedString());
            group.tuningStatus.set_current_total_meas_kw(numeric::ToLegacyDouble(totalMeasKw));
            auto currentTarget = numeric::Configured(
                group.tuningStatus.current_target_kw_decimal(),
                group.tuningStatus.current_target_kw());
            auto errorKw = currentTarget.has_value()
                               ? currentTarget->Subtract(totalMeasKw)
                               : std::expected<Decimal, numeric::DecimalError>(
                                     std::unexpected(currentTarget.error()));
            auto absoluteError = errorKw.has_value()
                                     ? numeric::Absolute(*errorKw)
                                     : std::expected<Decimal, numeric::DecimalError>(
                                           std::unexpected(errorKw.error()));
            auto tolerance = numeric::TuningTolerance(group.tuningConfig);
            if (absoluteError.has_value() && tolerance.has_value() &&
                *absoluteError <= *tolerance) {
              if (!group.tuningInRange) {
                group.tuningInRange = true;
                group.tuningEnteredRangeAt = now;
                group.tuningStatus.set_target_entry_elapsed_seconds(elapsedSeconds);
              }
              const auto stableSeconds = std::chrono::duration_cast<std::chrono::duration<double>>(now - group.tuningEnteredRangeAt).count();
              group.tuningStatus.set_stable_elapsed_seconds(stableSeconds);
              if (stableSeconds >= group.tuningConfig.stable_hold_time_seconds()) {
                if (group.tuningStatus.direction() == AGCProto::TUNING_DIRECTION_UP) {
                  group.tuningStatus.set_completed_up_tests(group.tuningStatus.completed_up_tests() + 1);
                } else {
                  group.tuningStatus.set_completed_down_tests(group.tuningStatus.completed_down_tests() + 1);
                }
                auto *candidate = group.tuningStatus.mutable_candidate_profile();
                Decimal totalWeight;
                for (const auto &member : group.config.members()) {
                  if (member.controllable()) {
                    auto weight = numeric::Weight(member);
                    const auto effectiveWeight =
                        weight.has_value() && *weight > numeric::Zero()
                            ? *weight
                            : numeric::One();
                    auto nextWeight = totalWeight.Add(effectiveWeight);
                    if (nextWeight.has_value()) {
                      totalWeight = *nextWeight;
                    }
                  }
                }
                for (int i = 0; i < group.config.members_size(); ++i) {
                  const auto &member = group.config.members(i);
                  if (!member.controllable()) {
                    continue;
                  }
                  AGCProto::MemberControlProfile *profile = nullptr;
                  for (int candidateIndex = 0; candidateIndex < candidate->members_size(); ++candidateIndex) {
                    if (candidate->members(candidateIndex).member_name() == member.member_name()) {
                      profile = candidate->mutable_members(candidateIndex);
                      break;
                    }
                  }
                  if (profile == nullptr) {
                    continue;
                  }
                  auto configuredWeight = numeric::Weight(member);
                  const auto share = configuredWeight.has_value() &&
                                             *configuredWeight > numeric::Zero()
                                         ? *configuredWeight
                                         : numeric::One();
                  auto shareRatio = share.Divide(totalWeight);
                  auto correction = errorKw.has_value() && shareRatio.has_value()
                                        ? errorKw->Multiply(*shareRatio)
                                        : std::expected<Decimal, numeric::DecimalError>(
                                              std::unexpected(
                                                  errorKw.has_value()
                                                      ? shareRatio.error()
                                                      : errorKw.error()));
                  Decimal currentMeasured;
                  if (static_cast<size_t>(i) < group.memberMeasRaw.size()) {
                    auto measured = engineeringValue(
                        group.config.members(i).p_meas(),
                        group.memberMeasRaw[static_cast<size_t>(i)]);
                    if (measured.has_value()) {
                      currentMeasured = *measured;
                    }
                  }
                  const auto initialMeasured =
                      static_cast<size_t>(i) < group.tuningPhaseInitialMeasKw.size()
                          ? group.tuningPhaseInitialMeasKw[static_cast<size_t>(i)]
                          : currentMeasured;
                  auto targetDelta = currentTarget.has_value()
                                         ? currentTarget->Subtract(group.tuningPreviousTargetKw)
                                         : std::expected<Decimal, numeric::DecimalError>(
                                               std::unexpected(currentTarget.error()));
                  auto measuredDelta = currentMeasured.Subtract(initialMeasured);
                  auto absoluteTargetDelta = targetDelta.has_value()
                                                 ? numeric::Absolute(*targetDelta)
                                                 : std::expected<Decimal, numeric::DecimalError>(
                                                       std::unexpected(targetDelta.error()));
                  auto absoluteMeasuredDelta = measuredDelta.has_value()
                                                   ? numeric::Absolute(*measuredDelta)
                                                   : std::expected<Decimal, numeric::DecimalError>(
                                                         std::unexpected(measuredDelta.error()));
                  auto targetThreshold = Decimal::Parse("0.000001");
                  auto measuredThreshold = Decimal::Parse("0.001");
                  if (absoluteTargetDelta.has_value() && absoluteMeasuredDelta.has_value() &&
                      targetThreshold.has_value() && measuredThreshold.has_value() &&
                      *absoluteTargetDelta > *targetThreshold &&
                      *absoluteMeasuredDelta > *measuredThreshold && shareRatio.has_value()) {
                    auto expectedMemberDelta = targetDelta->Multiply(*shareRatio);
                    auto gain = expectedMemberDelta.has_value()
                                    ? expectedMemberDelta->Divide(*measuredDelta)
                                    : std::expected<Decimal, numeric::DecimalError>(
                                          std::unexpected(expectedMemberDelta.error()));
                    auto absoluteGain = gain.has_value()
                                            ? numeric::Absolute(*gain)
                                            : std::expected<Decimal, numeric::DecimalError>(
                                                  std::unexpected(gain.error()));
                    auto minimumGain = Decimal::Parse("0.05");
                    auto maximumGain = Decimal::FromInt64(10);
                    if (absoluteGain.has_value() && minimumGain.has_value() &&
                        maximumGain.has_value()) {
                      auto estimatedGain = mskdsp::numeric::Clamp(
                          *absoluteGain, *minimumGain, *maximumGain);
                      if (estimatedGain.has_value()) {
                        if (group.tuningStatus.direction() == AGCProto::TUNING_DIRECTION_UP) {
                          profile->set_up_p_gain_decimal(estimatedGain->ToFixedString());
                          profile->set_up_p_gain(numeric::ToLegacyDouble(*estimatedGain));
                        } else {
                          profile->set_down_p_gain_decimal(estimatedGain->ToFixedString());
                          profile->set_down_p_gain(numeric::ToLegacyDouble(*estimatedGain));
                        }
                      }
                    }
                  }
                  if (correction.has_value()) {
                    const bool upward = group.tuningStatus.direction() == AGCProto::TUNING_DIRECTION_UP;
                    auto currentBias = upward ? numeric::UpBias(*profile)
                                              : numeric::DownBias(*profile);
                    auto nextBias = currentBias.has_value()
                                        ? (upward ? currentBias->Add(*correction)
                                                  : currentBias->Subtract(*correction))
                                        : std::expected<Decimal, numeric::DecimalError>(
                                              std::unexpected(currentBias.error()));
                    if (nextBias.has_value() && *nextBias < numeric::Zero()) {
                      nextBias = numeric::Zero();
                    }
                    if (nextBias.has_value()) {
                      if (upward) {
                        profile->set_up_bias_kw_decimal(nextBias->ToFixedString());
                        profile->set_up_bias_kw(numeric::ToLegacyDouble(*nextBias));
                      } else {
                        profile->set_down_bias_kw_decimal(nextBias->ToFixedString());
                        profile->set_down_bias_kw(numeric::ToLegacyDouble(*nextBias));
                      }
                    }
                  }
                }
                const bool enough = group.tuningStatus.completed_up_tests() >= group.tuningConfig.min_up_tests() &&
                                    group.tuningStatus.completed_down_tests() >= group.tuningConfig.min_down_tests();
                if (enough) {
                  group.tuningStatus.set_state(AGCProto::TUNING_STATE_COMPLETED);
                  group.state = AGCProto::GROUP_STATE_STOPPED;
                  ++group.controlRevision;
                  finish = true;
                } else {
                  const auto previousTargetKw = numeric::Configured(
                      group.tuningStatus.current_target_kw_decimal(),
                      group.tuningStatus.current_target_kw()).value_or(Decimal{});
                  const auto nextDirection = group.tuningStatus.direction() == AGCProto::TUNING_DIRECTION_UP
                                                  ? AGCProto::TUNING_DIRECTION_DOWN
                                                  : AGCProto::TUNING_DIRECTION_UP;
                  group.tuningStatus.set_direction(nextDirection);
                  const auto nextTarget = nextDirection == AGCProto::TUNING_DIRECTION_UP
                                              ? numeric::TuningUpper(group.tuningConfig)
                                              : numeric::TuningLower(group.tuningConfig);
                  if (nextTarget.has_value()) {
                    group.tuningStatus.set_current_target_kw_decimal(nextTarget->ToFixedString());
                    group.tuningStatus.set_current_target_kw(numeric::ToLegacyDouble(*nextTarget));
                  }
                  ++group.controlRevision;
                  group.tuningPhaseStartedAt = now;
                  group.tuningPreviousTargetKw = previousTargetKw;
                  group.tuningInitialCaptured = false;
                  group.tuningInRange = false;
                  group.tuningStatus.set_target_entry_elapsed_seconds(0.0);
                  group.tuningStatus.set_stable_elapsed_seconds(0.0);
                }
              }
            } else {
              group.tuningInRange = false;
              group.tuningStatus.set_stable_elapsed_seconds(0.0);
            }
            if (!finish && elapsedSeconds > static_cast<double>(group.tuningConfig.attempt_max_time_minutes()) * 60.0) {
              const auto previousTargetKw = numeric::Configured(
                  group.tuningStatus.current_target_kw_decimal(),
                  group.tuningStatus.current_target_kw()).value_or(Decimal{});
              const auto nextDirection = group.tuningStatus.direction() == AGCProto::TUNING_DIRECTION_UP
                                              ? AGCProto::TUNING_DIRECTION_DOWN
                                              : AGCProto::TUNING_DIRECTION_UP;
              group.tuningStatus.set_direction(nextDirection);
              const auto nextTarget = nextDirection == AGCProto::TUNING_DIRECTION_UP
                                          ? numeric::TuningUpper(group.tuningConfig)
                                          : numeric::TuningLower(group.tuningConfig);
              if (nextTarget.has_value()) {
                group.tuningStatus.set_current_target_kw_decimal(nextTarget->ToFixedString());
                group.tuningStatus.set_current_target_kw(numeric::ToLegacyDouble(*nextTarget));
              }
              ++group.controlRevision;
              group.tuningPhaseStartedAt = now;
              group.tuningInRange = false;
              group.tuningStatus.set_target_entry_elapsed_seconds(0.0);
              group.tuningStatus.set_stable_elapsed_seconds(0.0);
              group.tuningPreviousTargetKw = previousTargetKw;
              group.tuningInitialCaptured = false;
              LOG_WARNING("AGC 自动调试单轮超时，切换方向: group_name={}, direction={}", groupName,
                          static_cast<int>(group.tuningStatus.direction()));
            }
            const auto totalLimit = static_cast<double>(group.tuningConfig.total_time_minutes()) * 60.0;
            if (!finish && totalElapsedSeconds > totalLimit) {
              const bool enough = group.tuningStatus.completed_up_tests() >= group.tuningConfig.min_up_tests() &&
                                  group.tuningStatus.completed_down_tests() >= group.tuningConfig.min_down_tests();
              group.tuningStatus.set_state(enough ? AGCProto::TUNING_STATE_COMPLETED : AGCProto::TUNING_STATE_FAILED);
              if (!enough) {
                group.tuningStatus.set_last_error("调试总时间到期但未完成最低上调/下调次数");
              }
              group.state = AGCProto::GROUP_STATE_STOPPED;
              ++group.controlRevision;
              finish = true;
            }
            if (finish) {
              if (group.dcSubscribeThread.joinable()) {
                group.dcSubscribeThread.request_stop();
              }
              if (group.controlThread.joinable()) {
                group.controlThread.request_stop();
              }
              if (group.controlTrigger) {
                group.controlTrigger->signal.release();
              }
            } else {
              requestControlLocked(groupName, &group, "自动调试周期", "");
            }
          }
          if (finish) {
            LOG_INFO("AGC 自动调试任务结束: group_name={}", groupName);
            break;
          }
        }
      });
  *out = it->second.tuningStatus;
  lock.unlock();
  LOG_INFO("AGC 已创建自动调试任务: group_name={}, 目标范围=[{}, {}]kW, 总时间={}min, 最低上调/下调={}/{}",
           request.group_name(), targetLower->ToFixedString(), targetUpper->ToFixedString(),
           request.config().total_time_minutes(), request.config().min_up_tests(), request.config().min_down_tests());
  return grpc::Status::OK;
}

grpc::Status GroupManager::StopTuning(const std::string &groupName, AGCProto::TuningStatus *out) {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }
  std::shared_ptr<std::mutex> outputMutex;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    outputMutex = it->second.outputMutex;
  }
  std::unique_lock<std::mutex> outputLock;
  if (outputMutex) {
    outputLock = std::unique_lock<std::mutex>(*outputMutex);
  }
  bool wasRunning = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end()) {
      return makeNotFound(groupName);
    }
    wasRunning = it->second.tuningStatus.state() == AGCProto::TUNING_STATE_RUNNING;
    if (wasRunning) {
      it->second.tuningStatus.set_state(AGCProto::TUNING_STATE_STOPPED);
      it->second.tuningStatus.set_last_error("调试任务由上位机停止");
      ++it->second.controlRevision;
      LOG_INFO("AGC 已停止自动调试任务: group_name={}", groupName);
    }
  }
  if (outputLock.owns_lock()) {
    outputLock.unlock();
  }
  bool needsCleanup = wasRunning;
  if (!needsCleanup) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = groupsByName_.find(groupName);
    needsCleanup = it != groupsByName_.end() &&
                   (it->second.tuningThread.joinable() || it->second.controlThread.joinable() || it->second.dcSubscribeThread.joinable());
  }
  if (needsCleanup) {
    status = StopGroup(groupName);
    if (!status.ok()) {
      return status;
    }
  }
  return GetTuningStatus(groupName, out);
}

grpc::Status GroupManager::GetTuningStatus(const std::string &groupName, AGCProto::TuningStatus *out) const {
  if (out == nullptr) {
    return makeInvalid("out 为空");
  }
  auto status = validateGroupName(groupName);
  if (!status.ok()) {
    return status;
  }
  std::lock_guard<std::mutex> lock(mu_);
  auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end()) {
    return makeNotFound(groupName);
  }
  return fillTuningStatusLocked(it->second, out);
}

}  // namespace AGC
