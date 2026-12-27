#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/client_context.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <openssl/sha.h>

#include "DataCenterGrpcService.h"
#include "DataCenterStateStore.h"
#include "DataCenterVisiblePoints.hpp"
#include "Logger.h"

namespace {
class ScopedTempDir {
public:
  ScopedTempDir() {
    // Unix域套接字路径受系统长度限制，测试临时目录放到系统短路径下，
    // 避免仓库绝对路径较深时无法启动目标gRPC服务。
    std::error_code error;
    auto base = std::filesystem::temp_directory_path(error);
    if (error || base.empty()) {
      base = std::filesystem::current_path();
    }
    auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    path_ = base / ("data_center_grpc_service_test_tmp_" + std::to_string(ts));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const { return path_; }

private:
  std::filesystem::path path_;
};

class ScopedCwd {
public:
  explicit ScopedCwd(const std::filesystem::path& newCwd) :
    old_(std::filesystem::current_path()) {
    std::filesystem::current_path(newCwd);
  }

  ~ScopedCwd() { std::filesystem::current_path(old_); }

  ScopedCwd(const ScopedCwd&) = delete;
  ScopedCwd& operator=(const ScopedCwd&) = delete;

private:
  std::filesystem::path old_;
};

// 用目录阻断数据库文件路径，确定性模拟写库失败，退出作用域时恢复原有或缺失状态。
class ScopedDatabaseBlocker {
public:
  ScopedDatabaseBlocker() {
    std::filesystem::create_directories(path_.parent_path());
    if (std::filesystem::exists(path_)) {
      std::filesystem::rename(path_, backup_);
      backedUp_ = true;
    }
    std::filesystem::create_directory(path_);
  }

  ~ScopedDatabaseBlocker() {
    std::error_code error;
    std::filesystem::remove(path_, error);
    if (backedUp_) {
      std::filesystem::rename(backup_, path_, error);
    }
  }

  ScopedDatabaseBlocker(const ScopedDatabaseBlocker &) = delete;
  ScopedDatabaseBlocker &operator=(const ScopedDatabaseBlocker &) = delete;

private:
  const std::filesystem::path path_{"./conf/config.db"};
  const std::filesystem::path backup_{"./conf/config.db.test-backup"};
  bool backedUp_{false};
};

class BlockingCommandExecutor final : public DataCenterProto::CommandExecutor::Service {
public:
  grpc::Status ExecuteCommand(
      grpc::ServerContext* context,
      const DataCenterProto::ExecuteCommandRequest*,
      DataCenterProto::ExecuteCommandResponse*) override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      started_ = true;
      deadline_ = context == nullptr
                      ? std::chrono::system_clock::time_point::max()
                      : context->deadline();
    }
    cv_.notify_all();

    if (context == nullptr) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "目标测试服务上下文为空");
    }
    while (!context->IsCancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelled_ = true;
    }
    cv_.notify_all();
    return grpc::Status(grpc::StatusCode::CANCELLED, "目标测试服务观察到取消");
  }

  bool waitForStarted(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this]() { return started_; });
  }

  bool waitForCancelled(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this]() { return cancelled_; });
  }

  std::chrono::system_clock::time_point deadline() const {
    std::lock_guard<std::mutex> lock(mu_);
    return deadline_;
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool started_{false};
  bool cancelled_{false};
  std::chrono::system_clock::time_point deadline_ =
      std::chrono::system_clock::time_point::max();
};

class OrderedCommandExecutor : public DataCenterProto::CommandExecutor::Service {
public:
  grpc::Status ExecuteCommand(
      grpc::ServerContext* context,
      const DataCenterProto::ExecuteCommandRequest* request,
      DataCenterProto::ExecuteCommandResponse* response) override {
    const auto requestId = request == nullptr ? std::string() : request->request_id();
    bool block = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      requestIds_.push_back(requestId);
      block = requestIds_.size() == 1;
    }
    cv_.notify_all();

    if (block) {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this, context]() {
        return releaseFirst_ || (context != nullptr && context->IsCancelled());
      });
      if (context != nullptr && context->IsCancelled()) {
        return grpc::Status(grpc::StatusCode::CANCELLED, "首条测试命令被取消");
      }
    }

    if (response != nullptr) {
      response->set_status(DataCenterProto::COMMAND_ACCEPTED);
      if (request != nullptr && request->has_dst()) {
        *response->mutable_dst() = request->dst();
      }
    }
    return grpc::Status::OK;
  }

  bool waitForCount(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this, count]() { return requestIds_.size() >= count; });
  }

  void releaseFirst() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      releaseFirst_ = true;
    }
    cv_.notify_all();
  }

  std::vector<std::string> requestIds() const {
    std::lock_guard<std::mutex> lock(mu_);
    return requestIds_;
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::string> requestIds_;
  bool releaseFirst_{false};
};

class DataCenterGrpcServiceTest : public ::testing::Test {
protected:
  void SetUp() override {
    // 保持 Logger 输出路径稳定，避免每个测试切换工作目录后影响日志落点。
    ModuleManager::Logger::init("./log", "data_center_grpc_service_test.log");

    tmpDir_ = std::make_unique<ScopedTempDir>();
    cwd_ = std::make_unique<ScopedCwd>(tmpDir_->path());

    service_ = std::make_unique<DataCenter::DataCenterGrpcServiceImpl>();

    grpc::ServerBuilder builder;
    builder.RegisterService(service_.get());
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    server_ = builder.BuildAndStart();
    ASSERT_NE(server_, nullptr);
    ASSERT_GT(port_, 0);

    const auto addr = std::string("127.0.0.1:") + std::to_string(port_);
    channel_ = grpc::CreateChannel(addr, grpc::InsecureChannelCredentials());
    ASSERT_NE(channel_, nullptr);
    ASSERT_TRUE(channel_->WaitForConnected(std::chrono::system_clock::now() + std::chrono::seconds(2)));

    stub_ = DataCenterProto::DataCenterService::NewStub(channel_);
    ASSERT_NE(stub_, nullptr);
  }

  void TearDown() override {
    if (server_) {
      server_->Shutdown();
    }
    server_.reset();
    service_.reset();
    stub_.reset();
    channel_.reset();
    cwd_.reset();
    tmpDir_.reset();
  }

  DataCenterProto::ConnectionInfo GetOrCreateConnection(std::string moduleName, std::string connName) {
    grpc::ClientContext ctx;
    DataCenterProto::GetOrCreateConnectionRequest req;
    req.mutable_key()->set_module_name(std::move(moduleName));
    req.mutable_key()->set_conn_name(std::move(connName));
    DataCenterProto::ConnectionInfo resp;
    auto status = stub_->GetOrCreateConnection(&ctx, req, &resp);
    EXPECT_TRUE(status.ok()) << status.error_message();
    return resp;
  }

  static DataCenterProto::UpsertConnTagsRequest MakeTagRequest(uint32_t connId, std::initializer_list<const char*> tags, bool replace) {
    DataCenterProto::UpsertConnTagsRequest req;
    req.set_conn_id(connId);
    req.set_replace(replace);
    for (const auto* tag : tags) {
      req.add_tags(tag);
    }
    return req;
  }

  static grpc::Status RegisterTags(DataCenter::DataCenterGrpcServiceImpl& target, uint32_t connId,
                                   std::initializer_list<const char*> tags, bool replace = true) {
    grpc::ServerContext ctx;
    const auto req = MakeTagRequest(connId, tags, replace);
    DataCenterProto::Empty resp;
    return target.UpsertConnTags(&ctx, &req, &resp);
  }

  void UpsertConnTags(uint32_t connId, std::initializer_list<const char*> tags) {
    grpc::ClientContext ctx;
    const auto req = MakeTagRequest(connId, tags, true);
    DataCenterProto::Empty resp;
    auto status = stub_->UpsertConnTags(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
  }

  void UpsertRoutes(std::initializer_list<std::tuple<uint32_t, const char*, uint32_t, const char*>> routes) {
    grpc::ClientContext ctx;
    DataCenterProto::UpsertRoutesRequest req;
    req.set_replace(true);
    for (const auto& [srcConnId, srcTag, dstConnId, dstTag] : routes) {
      auto* route = req.add_routes();
      route->mutable_src()->set_conn_id(srcConnId);
      route->mutable_src()->set_tag(srcTag);
      route->mutable_dst()->set_conn_id(dstConnId);
      route->mutable_dst()->set_tag(dstTag);
    }
    DataCenterProto::Empty resp;
    auto status = stub_->UpsertRoutes(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
  }

  void UpsertStableRoutes(std::initializer_list<std::tuple<const char*, const char*, const char*, const char*, const char*, const char*>> routes) {
    grpc::ClientContext ctx;
    DataCenterProto::UpsertRoutesRequest req;
    req.set_replace(true);
    for (const auto& [srcModule, srcConn, srcTag, dstModule, dstConn, dstTag] : routes) {
      auto* route = req.add_routes();
      route->mutable_src()->set_module_name(srcModule);
      route->mutable_src()->set_conn_name(srcConn);
      route->mutable_src()->set_tag(srcTag);
      route->mutable_dst()->set_module_name(dstModule);
      route->mutable_dst()->set_conn_name(dstConn);
      route->mutable_dst()->set_tag(dstTag);
    }
    DataCenterProto::Empty resp;
    auto status = stub_->UpsertRoutes(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
  }

  std::unique_ptr<grpc::Server> StartExecutor(const std::string& module, grpc::Service& executor) {
    std::filesystem::create_directories("socket");
    const auto socket = std::filesystem::absolute("socket/" + module + ".sock").string();
    grpc::ServerBuilder builder;
    builder.RegisterService(&executor);
    builder.AddListeningPort("unix:" + socket, grpc::InsecureServerCredentials());
    return builder.BuildAndStart();
  }

  static DataCenterProto::AgvcSetpointRequest MakeSetpoint(const DataCenterProto::ConnectionInfo& group) {
    DataCenterProto::AgvcSetpointRequest request;
    request.mutable_dst()->set_module_name(group.module_name());
    request.mutable_dst()->set_conn_name(group.conn_name());
    request.mutable_dst()->set_conn_id(group.conn_id());
    request.mutable_dst()->set_tag("调节");
    request.set_request_id("上位机甲");
    request.set_engineering_value_decimal("32.5");
    auto* spec = request.mutable_spec();
    const bool active = group.module_name() == "AGC";
    spec->set_kind(active ? DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER : DataCenterProto::AgvcSetpointSpec::REACTIVE_POWER);
    spec->set_scale_decimal("2");
    spec->set_offset_decimal("2");
    spec->set_unit(active ? "kW" : "kvar");
    spec->set_control_mode(1);
    return request;
  }

  DataCenterProto::ExecuteCommandResponse ExecuteSetpoint(
      const DataCenterProto::AgvcSetpointRequest& request, grpc::StatusCode expected = grpc::StatusCode::OK) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
    DataCenterProto::ExecuteCommandResponse response;
    const auto status = stub_->ExecuteAgvcSetpoint(&context, request, &response);
    EXPECT_EQ(status.error_code(), expected) << status.error_message();
    return response;
  }

  DataCenterProto::GetLatestResponse CommandCache(uint32_t groupId) {
    grpc::ClientContext context;
    DataCenterProto::GetLatestRequest query;
    query.set_conn_id(groupId);
    DataCenterProto::GetLatestResponse latest;
    EXPECT_TRUE(stub_->GetLatest(&context, query, &latest).ok());
    return latest;
  }

  void PublishVisible(uint32_t connId, const char* tag, int64_t value, int64_t timestamp,
                      std::optional<uint32_t> flags = std::nullopt) {
    DataCenterProto::PublishRequest request;
    request.set_conn_id(connId);
    request.set_tag(tag);
    request.mutable_value()->set_int_value(value);
    request.set_ts_ms(timestamp);
    if (flags) request.set_quality_flags(*flags);
    else request.set_quality(DataCenterProto::QUALITY_GOOD);
    grpc::ClientContext context;
    DataCenterProto::Empty response;
    ASSERT_TRUE(stub_->Publish(&context, request, &response).ok());
  }

  DataCenterProto::ReadVisiblePointsResponse ReadVisible(
      const DataCenterProto::ReadVisiblePointsRequest& request,
      grpc::StatusCode expected = grpc::StatusCode::OK) {
    grpc::ClientContext context;
    DataCenterProto::ReadVisiblePointsResponse response;
    const auto status = stub_->ReadVisiblePoints(&context, request, &response);
    EXPECT_EQ(status.error_code(), expected) << status.error_message();
    return response;
  }

  std::unique_ptr<ScopedTempDir> tmpDir_;
  std::unique_ptr<ScopedCwd> cwd_;
  std::unique_ptr<DataCenter::DataCenterGrpcServiceImpl> service_;
  std::unique_ptr<grpc::Server> server_;
  int port_{0};
  std::shared_ptr<grpc::Channel> channel_;
  std::unique_ptr<DataCenterProto::DataCenterService::Stub> stub_;
};
}  // 命名空间结束

namespace {
// 验证监视窗口以目的点去重，按两端任一连接匹配，来源切换时废弃旧筛选版本。
TEST_F(DataCenterGrpcServiceTest, MonitorPageIncludesEitherEndpointAndTracksLastSource) {
  const auto a = GetOrCreateConnection("RTU", "甲").conn_id();
  const auto b = GetOrCreateConnection("RTU", "乙").conn_id();
  const auto dst = GetOrCreateConnection("IEC104", "调度").conn_id();
  UpsertRoutes({{a, "A", dst, "有功1"}, {a, "A", dst, "有功2"}, {b, "B", dst, "有功1"}});
  PublishVisible(a, "A", 42, 100, 0u);
  DataCenterProto::QueryPageRequest query;
  query.set_kind(DataCenterProto::QueryPageRequest::MONITOR);
  query.set_limit(1);
  query.set_either_conn_id(a);
  auto read = [&] {
    grpc::ClientContext context;
    DataCenterProto::QueryPageResponse page;
    EXPECT_TRUE(stub_->QueryPage(&context, query, &page).ok());
    return page;
  };
  const auto initial = read();
  EXPECT_EQ(initial.total(), 2u);
  ASSERT_EQ(initial.updates_size(), 1);
  EXPECT_EQ(initial.updates(0).dst_tag(), "有功1");
  EXPECT_TRUE(initial.updates(0).has_quality_flags());
  EXPECT_EQ(initial.connections_size(), 2);
  PublishVisible(a, "A", 43, 110);
  const auto refreshed = read();
  EXPECT_EQ(refreshed.revision(), initial.revision());
  ASSERT_EQ(refreshed.updates_size(), 1);
  EXPECT_EQ(refreshed.updates(0).value().int_value(), 43);
  query.set_offset(1);
  const auto second = read();
  ASSERT_EQ(second.updates_size(), 1);
  EXPECT_EQ(second.updates(0).dst_tag(), "有功2");
  EXPECT_EQ(second.updates(0).value().int_value(), 43);
  query.set_offset(0);
  PublishVisible(b, "B", 44, 120);
  const auto changed = read();
  EXPECT_NE(changed.revision(), initial.revision());
  ASSERT_EQ(changed.total(), 1u);
  ASSERT_EQ(changed.updates_size(), 1);
  EXPECT_EQ(changed.updates(0).dst_tag(), "有功2");
  query.set_either_conn_id(dst);
  EXPECT_EQ(read().total(), 2u);
  query.set_search("b");
  const auto match = read();
  ASSERT_EQ(match.total(), 1u);
  ASSERT_EQ(match.updates_size(), 1);
  EXPECT_EQ(match.updates(0).src_conn_id(), b);
}

class QualityRecordingCommandExecutor : public DataCenterProto::CommandExecutor::Service {
public:
  grpc::Status ExecuteCommand(grpc::ServerContext *,
                              const DataCenterProto::ExecuteCommandRequest *request,
                              DataCenterProto::ExecuteCommandResponse *response) override {
    std::lock_guard<std::mutex> lock(mu_);
    requests_.push_back(*request);
    if (nextReply_) {
      *response = std::move(*nextReply_);
      nextReply_.reset();
    } else {
      response->set_status(DataCenterProto::COMMAND_ACCEPTED);
      *response->mutable_dst() = request->dst();
    }
    return grpc::Status::OK;
  }

  std::vector<DataCenterProto::ExecuteCommandRequest> Requests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_;
  }

  void ReplyNext(DataCenterProto::ExecuteCommandResponse reply) {
    std::lock_guard<std::mutex> lock(mu_);
    nextReply_ = std::move(reply);
  }

private:
  mutable std::mutex mu_;
  std::vector<DataCenterProto::ExecuteCommandRequest> requests_;
  std::optional<DataCenterProto::ExecuteCommandResponse> nextReply_;
};

// 复用现有执行器的记录或阻塞逻辑，只有新版替身支持带绑定校验的调节接口。
template <typename Executor>
class BoundAgvcExecutor final : public Executor {
public:
  grpc::Status ExecuteBoundAgvcSetpoint(grpc::ServerContext* context,
                                        const DataCenterProto::ExecuteCommandRequest* request,
                                        DataCenterProto::ExecuteCommandResponse* response) override {
    if (!request->has_agvc_setpoint_spec()) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "普通命令不得进入上位机调节接口"};
    }
    return Executor::ExecuteCommand(context, request, response);
  }
};
}  // 命名空间结束

// 验证：订阅快照及实时批量更新保留组合位、未知高位和零/缺席，冲突请求不广播。
TEST_F(DataCenterGrpcServiceTest, QualityFlagsSurviveSnapshotAndRealtimeSubscription) {
  const auto source = GetOrCreateConnection("ModbusRTU", "quality-source");
  const auto destination = GetOrCreateConnection("IEC104", "quality-destination");
  UpsertConnTags(source.conn_id(), {"A"});
  UpsertConnTags(destination.conn_id(), {"B"});
  UpsertRoutes({{source.conn_id(), "A", destination.conn_id(), "B"}});
  DataCenterProto::PublishRequest initial;
  initial.set_conn_id(source.conn_id());
  initial.set_tag("A");
  initial.mutable_value()->set_int_value(1);
  initial.set_quality_flags(0xF1);
  DataCenterProto::Empty empty;
  grpc::ClientContext publishContext;
  ASSERT_TRUE(stub_->Publish(&publishContext, initial, &empty).ok());
  grpc::ClientContext subscriptionContext;
  subscriptionContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::SubscribeRequest subscription;
  subscription.set_conn_id(destination.conn_id());
  subscription.set_snapshot(true);
  auto reader = stub_->Subscribe(&subscriptionContext, subscription);
  DataCenterProto::PointUpdate update;
  ASSERT_TRUE(reader->Read(&update));
  EXPECT_TRUE(update.has_quality_flags());
  EXPECT_EQ(update.quality_flags(), 0xF1u);
  EXPECT_EQ(update.quality(), DataCenterProto::QUALITY_BAD);

  DataCenterProto::PublishRequest conflict = initial;
  conflict.mutable_value()->set_int_value(-1);
  conflict.set_quality(DataCenterProto::QUALITY_GOOD);
  grpc::ClientContext conflictContext;
  EXPECT_EQ(stub_->Publish(&conflictContext, conflict, &empty).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  DataCenterProto::BatchPublishRequest conflictingBatch;
  *conflictingBatch.add_points() = initial;
  conflictingBatch.mutable_points(0)->mutable_value()->set_int_value(-2);
  *conflictingBatch.add_points() = conflict;
  grpc::ClientContext batchConflictContext;
  EXPECT_EQ(stub_->BatchPublish(&batchConflictContext, conflictingBatch, &empty).error_code(),
            grpc::StatusCode::INVALID_ARGUMENT);

  const std::vector<std::optional<uint32_t>> flags{0x71u, 0x80000000u, 0x80000080u, 0u, std::nullopt};
  int64_t value = 1;
  for (const auto &flag : flags) {
    DataCenterProto::BatchPublishRequest batch;
    auto *point = batch.add_points();
    point->set_conn_id(source.conn_id());
    point->set_tag("A");
    point->mutable_value()->set_int_value(++value);
    if (flag) point->set_quality_flags(*flag);
    else point->set_quality(DataCenterProto::QUALITY_BAD);
    grpc::ClientContext context;
    ASSERT_TRUE(stub_->BatchPublish(&context, batch, &empty).ok());
    ASSERT_TRUE(reader->Read(&update));
    EXPECT_EQ(update.value().int_value(), value);
    EXPECT_EQ(update.has_quality_flags(), flag.has_value());
    if (flag) EXPECT_EQ(update.quality_flags(), *flag);
    const auto expected = !flag || (*flag & 0x80) != 0 ? DataCenterProto::QUALITY_BAD
        : *flag == 0 ? DataCenterProto::QUALITY_GOOD : DataCenterProto::QUALITY_UNCERTAIN;
    EXPECT_EQ(update.quality(), expected);
    DataCenterProto::GetSourceLatestRequest sourceQuery;
    sourceQuery.set_conn_id(source.conn_id());
    DataCenterProto::GetSourceLatestResponse sourceLatest;
    grpc::ClientContext queryContext;
    ASSERT_TRUE(stub_->GetSourceLatest(&queryContext, sourceQuery, &sourceLatest).ok());
    ASSERT_EQ(sourceLatest.updates_size(), 1);
    EXPECT_EQ(sourceLatest.updates(0).quality(), expected);
    EXPECT_EQ(sourceLatest.updates(0).has_quality_flags(), flag.has_value());
    if (flag) EXPECT_EQ(sourceLatest.updates(0).quality_flags(), *flag);
  }
  subscriptionContext.TryCancel();
  reader->Finish();
}

// 验证：命令品质在执行前归一并透传，接受后仅保存目的缓存；冲突不调用目标或更改缓存。
TEST_F(DataCenterGrpcServiceTest, ExecuteCommandNormalizesQualityFlagsBeforeForwardingAndCaching) {
  std::filesystem::create_directories("socket");
  const auto targetSocket = std::filesystem::absolute("socket/IEC61850.sock").string();
  QualityRecordingCommandExecutor executor;
  grpc::ServerBuilder builder;
  builder.RegisterService(&executor);
  builder.AddListeningPort("unix:" + targetSocket, grpc::InsecureServerCredentials());
  auto targetServer = builder.BuildAndStart();
  ASSERT_NE(targetServer, nullptr);
  const auto source = GetOrCreateConnection("IEC104", "quality-command-source");
  const auto destination = GetOrCreateConnection("IEC61850", "quality-command-target");
  UpsertConnTags(source.conn_id(), {"Command"});
  UpsertConnTags(destination.conn_id(), {"Command"});
  UpsertStableRoutes({{"IEC104", "quality-command-source", "Command",
                       "IEC61850", "quality-command-target", "Command"}});
  const std::vector<std::optional<uint32_t>> flags{0xF1u, 0x80000000u, 0u, std::nullopt};
  grpc::ClientContext subscriptionContext;
  subscriptionContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  std::unique_ptr<grpc::ClientReader<DataCenterProto::PointUpdate>> reader;
  int64_t value = 0;
  for (const auto &flag : flags) {
    DataCenterProto::ExecuteCommandRequest request;
    request.mutable_src()->set_conn_id(source.conn_id());
    request.mutable_src()->set_tag("Command");
    request.mutable_value()->set_int_value(++value);
    request.set_timeout_ms(1000);
    if (flag) request.set_quality_flags(*flag);
    else request.set_quality(DataCenterProto::QUALITY_BAD);
    const auto expected = !flag || (*flag & 0x80) != 0 ? DataCenterProto::QUALITY_BAD
        : *flag == 0 ? DataCenterProto::QUALITY_GOOD : DataCenterProto::QUALITY_UNCERTAIN;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    DataCenterProto::ExecuteCommandResponse response;
    ASSERT_TRUE(stub_->ExecuteCommand(&context, request, &response).ok());
    ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
    const auto received = executor.Requests();
    ASSERT_EQ(received.size(), static_cast<size_t>(value));
    EXPECT_EQ(received.back().quality(), expected);
    EXPECT_EQ(received.back().has_quality_flags(), flag.has_value());
    if (flag) EXPECT_EQ(received.back().quality_flags(), *flag);
    DataCenterProto::GetLatestRequest query;
    query.set_conn_id(destination.conn_id());
    DataCenterProto::GetLatestResponse latest;
    grpc::ClientContext queryContext;
    ASSERT_TRUE(stub_->GetLatest(&queryContext, query, &latest).ok());
    ASSERT_EQ(latest.updates_size(), 1);
    EXPECT_EQ(latest.updates(0).quality(), expected);
    EXPECT_EQ(latest.updates(0).has_quality_flags(), flag.has_value());
    if (flag) EXPECT_EQ(latest.updates(0).quality_flags(), *flag);
    EXPECT_EQ(latest.updates(0).value().int_value(), value);
    if (!reader) {
      DataCenterProto::SubscribeRequest subscription;
      subscription.set_conn_id(destination.conn_id());
      subscription.set_snapshot(true);
      reader = stub_->Subscribe(&subscriptionContext, subscription);
      DataCenterProto::PointUpdate snapshot;
      ASSERT_TRUE(reader->Read(&snapshot));
      EXPECT_EQ(snapshot.value().int_value(), value);
      EXPECT_EQ(snapshot.quality_flags(), *flag);
    }
    for (const auto conflictingQuality : {DataCenterProto::QUALITY_BAD, DataCenterProto::QUALITY_UNCERTAIN}) {
      auto conflict = request;
      conflict.set_quality_flags(0);
      conflict.set_quality(conflictingQuality);
      conflict.mutable_value()->set_int_value(-1);
      grpc::ClientContext conflictContext;
      EXPECT_EQ(stub_->ExecuteCommand(&conflictContext, conflict, &response).error_code(),
                grpc::StatusCode::INVALID_ARGUMENT);
    }
    EXPECT_EQ(executor.Requests().size(), received.size());
    grpc::ClientContext afterContext;
    DataCenterProto::GetLatestResponse after;
    ASSERT_TRUE(stub_->GetLatest(&afterContext, query, &after).ok());
    EXPECT_EQ(after.SerializeAsString(), latest.SerializeAsString());
  }
  DataCenterProto::GetSourceLatestRequest sourceQuery;
  sourceQuery.set_conn_id(source.conn_id());
  DataCenterProto::GetSourceLatestResponse sourceLatest;
  grpc::ClientContext sourceContext;
  ASSERT_TRUE(stub_->GetSourceLatest(&sourceContext, sourceQuery, &sourceLatest).ok());
  EXPECT_EQ(sourceLatest.updates_size(), 0);
  // 用随后明确发布的标记结束等待；若命令错误广播，读到的第一条会是命令而非标记。
  DataCenterProto::PublishRequest marker;
  marker.set_conn_id(source.conn_id());
  marker.set_tag("Command");
  marker.mutable_value()->set_int_value(100);
  marker.set_quality_flags(0);
  DataCenterProto::Empty empty;
  grpc::ClientContext markerContext;
  ASSERT_TRUE(stub_->Publish(&markerContext, marker, &empty).ok());
  DataCenterProto::PointUpdate published;
  ASSERT_TRUE(reader->Read(&published));
  EXPECT_EQ(published.value().int_value(), 100);
  EXPECT_TRUE(published.has_quality_flags());
  EXPECT_EQ(published.quality_flags(), 0u);
  subscriptionContext.TryCancel();
  reader->Finish();
  targetServer->Shutdown();
}

// 验证：首次落盘前可阻断数据库路径，解除阻断后仍保持数据库及备份不存在。
TEST_F(DataCenterGrpcServiceTest, DatabaseBlockerRestoresMissingDatabasePath) {
  SCOPED_TRACE("数据库尚未创建时阻断并恢复路径");
  ASSERT_FALSE(std::filesystem::exists("./conf/config.db"));
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_TRUE(std::filesystem::is_directory("./conf/config.db"));
    EXPECT_FALSE(std::filesystem::exists("./conf/config.db.test-backup"));
  }
  EXPECT_FALSE(std::filesystem::exists("./conf/config.db"));
  EXPECT_FALSE(std::filesystem::exists("./conf/config.db.test-backup"));
}

// 验证：已有数据库阻断期间保存备份，解除后恢复原连接内容且不遗留备份。
TEST_F(DataCenterGrpcServiceTest, DatabaseBlockerRestoresExistingDatabaseContents) {
  SCOPED_TRACE("已有数据库阻断后恢复原连接快照");
  const auto connection = GetOrCreateConnection("ModbusRTU", "blocker-restore");
  ASSERT_NE(connection.conn_id(), 0u);
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_TRUE(std::filesystem::is_directory("./conf/config.db"));
    EXPECT_TRUE(std::filesystem::is_regular_file("./conf/config.db.test-backup"));
  }
  EXPECT_TRUE(std::filesystem::is_regular_file("./conf/config.db"));
  EXPECT_FALSE(std::filesystem::exists("./conf/config.db.test-backup"));
  DataCenter::DataCenterStateStore store;
  DataCenterProto::DataCenterState persisted;
  ASSERT_TRUE(store.Load(&persisted).ok());
  ASSERT_EQ(persisted.connections().conns_size(), 1);
  EXPECT_EQ(persisted.connections().conns(0).SerializeAsString(), connection.SerializeAsString());
}

// 验证：已成功落盘的连接重复获取时不访问数据库，即使数据库路径不可写仍返回原 ID。
TEST_F(DataCenterGrpcServiceTest, ExistingConnectionDoesNotRequireDatabaseWrite) {
  const auto connection = GetOrCreateConnection("ModbusRTU", "existing");
  ASSERT_NE(connection.conn_id(), 0u);

  ScopedDatabaseBlocker blocker;
  const auto repeated = GetOrCreateConnection("ModbusRTU", "existing");
  EXPECT_EQ(repeated.SerializeAsString(), connection.SerializeAsString());
}

// 验证：模块重启后，覆盖等价标签、追加已有标签和重复注册空表均不依赖写库，非法请求仍被拒绝。
TEST_F(DataCenterGrpcServiceTest, RestoredTagSetsDoNotRequireDatabaseWrite) {
  const auto id = GetOrCreateConnection("ModbusRTU", "恢复连接").conn_id();
  const auto emptyId = GetOrCreateConnection("ModbusRTU", "空表").conn_id();
  UpsertConnTags(id, {"A", "B"});
  UpsertConnTags(emptyId, {});

  DataCenter::DataCenterGrpcServiceImpl restored;
  ScopedDatabaseBlocker blocker;
  EXPECT_TRUE(RegisterTags(restored, id, {"B", "A", "A"}).ok());
  EXPECT_TRUE(RegisterTags(restored, id, {"B"}, false).ok());
  EXPECT_TRUE(RegisterTags(restored, id, {}, false).ok());
  EXPECT_TRUE(RegisterTags(restored, emptyId, {}).ok());
  EXPECT_EQ(RegisterTags(restored, id, {"A", ""}, false).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(RegisterTags(restored, 0, {}).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(RegisterTags(restored, 999, {}).error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(RegisterTags(restored, id, {"A", "A"}).error_code(), grpc::StatusCode::INTERNAL);
}

// 验证：追加新标签落盘失败后，重复请求及其他未变注册都须重试整份状态，成功后恢复免写库路径。
TEST_F(DataCenterGrpcServiceTest, DuplicateTagRegistrationRetriesPendingState) {
  const auto id = GetOrCreateConnection("ModbusRTU", "甲").conn_id();
  const auto other = GetOrCreateConnection("ModbusRTU", "乙").conn_id();
  UpsertConnTags(id, {"A"});
  UpsertConnTags(other, {"C"});
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_EQ(RegisterTags(*service_, id, {"B", "A"}, false).error_code(), grpc::StatusCode::INTERNAL);
    EXPECT_EQ(RegisterTags(*service_, id, {""}).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(RegisterTags(*service_, id, {"B"}, false).error_code(), grpc::StatusCode::INTERNAL);
    EXPECT_EQ(RegisterTags(*service_, other, {"C"}).error_code(), grpc::StatusCode::INTERNAL);
  }
  ASSERT_TRUE(RegisterTags(*service_, other, {"C"}).ok());
  DataCenter::DataCenterGrpcServiceImpl restored;
  ScopedDatabaseBlocker blocker;
  EXPECT_TRUE(RegisterTags(restored, id, {"A", "B"}).ok());
  EXPECT_TRUE(RegisterTags(*service_, id, {"B", "A"}).ok());
}

// 验证：首次注册空表须落盘，并将引用该连接的路由与标签表一同更新。
TEST_F(DataCenterGrpcServiceTest, FirstEmptyTagRegistrationPersistsPrunedRoutes) {
  const auto src = GetOrCreateConnection("ModbusRTU", "源").conn_id();
  const auto dst = GetOrCreateConnection("IEC104", "目的").conn_id();
  UpsertRoutes({{src, "A", dst, "B"}});
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_EQ(RegisterTags(*service_, dst, {}).error_code(), grpc::StatusCode::INTERNAL);
  }
  ASSERT_TRUE(RegisterTags(*service_, dst, {}).ok());
  DataCenter::DataCenterStateStore store;
  DataCenterProto::DataCenterState saved;
  ASSERT_TRUE(store.Load(&saved).ok());
  ASSERT_EQ(saved.conn_tags().conn_tags_size(), 1);
  EXPECT_EQ(saved.conn_tags().conn_tags(0).conn_id(), dst);
  EXPECT_EQ(saved.conn_tags().conn_tags(0).tags_size(), 0);
  EXPECT_EQ(saved.routes().routes_size(), 0);

  // 没有可裁剪的路由时，首次增量注册空表本身也必须触发保存。
  ScopedDatabaseBlocker blocker;
  EXPECT_EQ(RegisterTags(*service_, src, {}, false).error_code(), grpc::StatusCode::INTERNAL);
}

// 验证：加载和保存时保留文件元数据与路由摘要，持久化诊断不再输出整库哈希。
TEST_F(DataCenterGrpcServiceTest, PersistenceLogsKeepMetadataWithoutDatabaseHash) {
  struct LogCapture {
    std::ostringstream stream;
    decltype(boost::log::add_console_log(stream)) sink = boost::log::add_console_log(
        stream,
        boost::log::keywords::format = (boost::log::expressions::stream << boost::log::expressions::smessage));
    ~LogCapture() { boost::log::core::get()->remove_sink(sink); }
  } logs;
  const auto id = GetOrCreateConnection("ModbusRTU", "持久化日志").conn_id();
  DataCenter::DataCenterGrpcServiceImpl restored;
  ScopedDatabaseBlocker blocker;
  EXPECT_EQ(RegisterTags(restored, id, {"A"}).error_code(), grpc::StatusCode::INTERNAL);

  const auto messages = logs.stream.str();
  EXPECT_NE(messages.find("阶段=启动模块 DataCenter 加载完整状态后"), std::string::npos);
  EXPECT_NE(messages.find("阶段=状态落盘后"), std::string::npos);
  EXPECT_NE(messages.find("阶段=状态落盘失败后"), std::string::npos);
  EXPECT_NE(messages.find("数据库大小="), std::string::npos);
  EXPECT_NE(messages.find("路由hash="), std::string::npos);
  EXPECT_EQ(messages.find("数据库hash="), std::string::npos);
}

// 验证：新连接仍保存完整状态，重新构造服务后可读取相同主键及 ID。
TEST_F(DataCenterGrpcServiceTest, NewConnectionsPersistAcrossServiceRecreation) {
  const auto first = GetOrCreateConnection("ModbusRTU", "first");
  const auto second = GetOrCreateConnection("ModbusRTU", "second");
  ASSERT_NE(first.conn_id(), second.conn_id());

  DataCenter::DataCenterGrpcServiceImpl restored;
  grpc::ServerContext context;
  DataCenterProto::Empty request;
  DataCenterProto::ListConnectionsResponse response;
  ASSERT_TRUE(restored.ListConnections(&context, &request, &response).ok());
  ASSERT_EQ(response.conns_size(), 2);
  // 连接目录额外返回未注册标签的显式零，原始连接信息保持不变。
  auto expectedFirst = first;
  auto expectedSecond = second;
  expectedFirst.set_tag_count(0);
  expectedSecond.set_tag_count(0);
  EXPECT_EQ(response.conns(0).SerializeAsString(), expectedFirst.SerializeAsString());
  EXPECT_EQ(response.conns(1).SerializeAsString(), expectedSecond.SerializeAsString());

  ScopedDatabaseBlocker blocker;
  grpc::ServerContext lookupContext;
  DataCenterProto::GetOrCreateConnectionRequest lookupRequest;
  lookupRequest.mutable_key()->set_module_name(first.module_name());
  lookupRequest.mutable_key()->set_conn_name(first.conn_name());
  DataCenterProto::ConnectionInfo lookupResponse;
  ASSERT_TRUE(restored.GetOrCreateConnection(&lookupContext, &lookupRequest, &lookupResponse).ok());
  EXPECT_EQ(lookupResponse.SerializeAsString(), first.SerializeAsString());
}

// 验证：新建落盘失败后不能因内存已有连接误报成功，恢复数据库后重试保存原 ID。
TEST_F(DataCenterGrpcServiceTest, FailedCreationRetriesPersistenceBeforeReturningSuccess) {
  DataCenterProto::GetOrCreateConnectionRequest request;
  request.mutable_key()->set_module_name("ModbusRTU");
  request.mutable_key()->set_conn_name("retry");
  uint32_t allocatedId = 0;
  {
    ScopedDatabaseBlocker blocker;
    for (int attempt = 0; attempt < 2; ++attempt) {
      grpc::ServerContext context;
      DataCenterProto::ConnectionInfo response;
      const auto status = service_->GetOrCreateConnection(&context, &request, &response);
      EXPECT_EQ(status.error_code(), grpc::StatusCode::INTERNAL);
      ASSERT_NE(response.conn_id(), 0u);
      if (attempt == 0) {
        allocatedId = response.conn_id();
      } else {
        EXPECT_EQ(response.conn_id(), allocatedId);
      }
    }
  }

  EXPECT_EQ(GetOrCreateConnection("ModbusRTU", "retry").conn_id(), allocatedId);
  DataCenter::DataCenterStateStore store;
  DataCenterProto::DataCenterState persisted;
  ASSERT_TRUE(store.Load(&persisted).ok());
  ASSERT_EQ(persisted.connections().conns_size(), 1);
  EXPECT_EQ(persisted.connections().conns(0).conn_id(), allocatedId);
}

// 验证：其他状态变更落盘失败时，获取已有连接仍重试保存，成功后才恢复免写库路径。
TEST_F(DataCenterGrpcServiceTest, ExistingConnectionRetriesOtherFailedStateChanges) {
  const auto connection = GetOrCreateConnection("ModbusRTU", "with-tags");
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_EQ(RegisterTags(*service_, connection.conn_id(), {"功率"}).error_code(), grpc::StatusCode::INTERNAL);

    grpc::ServerContext retryContext;
    DataCenterProto::GetOrCreateConnectionRequest retryRequest;
    retryRequest.mutable_key()->set_module_name("ModbusRTU");
    retryRequest.mutable_key()->set_conn_name("with-tags");
    DataCenterProto::ConnectionInfo retryResponse;
    EXPECT_EQ(service_->GetOrCreateConnection(&retryContext, &retryRequest, &retryResponse).error_code(), grpc::StatusCode::INTERNAL);
  }

  EXPECT_EQ(GetOrCreateConnection("ModbusRTU", "with-tags").conn_id(), connection.conn_id());
  DataCenter::DataCenterStateStore store;
  DataCenterProto::DataCenterState persisted;
  ASSERT_TRUE(store.Load(&persisted).ok());
  ASSERT_EQ(persisted.conn_tags().conn_tags_size(), 1);
  ASSERT_EQ(persisted.conn_tags().conn_tags(0).tags_size(), 1);
  EXPECT_EQ(persisted.conn_tags().conn_tags(0).tags(0), "功率");
  {
    ScopedDatabaseBlocker blocker;
    EXPECT_EQ(GetOrCreateConnection("ModbusRTU", "with-tags").conn_id(), connection.conn_id());
  }
}

// 验证：连接生命周期（创建/重命名/删除）与 UpsertConnection 的冲突/未分配错误能正确返回。
TEST_F(DataCenterGrpcServiceTest, ConnectionLifecycleAndUpsertConnectionValidations) {
  const auto conn1 = GetOrCreateConnection("ModbusRTU", "mb-1");
  const auto conn2 = GetOrCreateConnection("IEC104", "104-1");
  ASSERT_NE(conn1.conn_id(), 0u);
  ASSERT_NE(conn2.conn_id(), 0u);

  {
    grpc::ClientContext ctx;
    DataCenterProto::Empty req;
    DataCenterProto::ListConnectionsResponse resp;
    ASSERT_TRUE(stub_->ListConnections(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.conns_size(), 2);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::RenameConnectionRequest req;
    req.mutable_old_key()->set_module_name("ModbusRTU");
    req.mutable_old_key()->set_conn_name("mb-1");
    req.mutable_new_key()->set_module_name("ModbusRTU");
    req.mutable_new_key()->set_conn_name("mb-renamed");
    DataCenterProto::ConnectionInfo resp;
    auto status = stub_->RenameConnection(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(resp.conn_id(), conn1.conn_id());
    EXPECT_EQ(resp.conn_name(), "mb-renamed");
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::UpsertConnectionRequest req;
    req.mutable_conn()->set_conn_id(999);
    req.mutable_conn()->set_module_name("X");
    req.mutable_conn()->set_conn_name("Y");
    DataCenterProto::Empty resp;
    auto status = stub_->UpsertConnection(&ctx, req, &resp);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::UpsertConnectionRequest req;
    req.mutable_conn()->set_conn_id(conn1.conn_id());
    req.mutable_conn()->set_module_name("IEC104");
    req.mutable_conn()->set_conn_name("104-1");
    DataCenterProto::Empty resp;
    auto status = stub_->UpsertConnection(&ctx, req, &resp);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.error_code(), grpc::StatusCode::ALREADY_EXISTS);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::DeleteConnectionRequest req;
    req.mutable_key()->set_module_name("IEC104");
    req.mutable_key()->set_conn_name("104-1");
    DataCenterProto::Empty resp;
    auto status = stub_->DeleteConnection(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::Empty req;
    DataCenterProto::ListConnectionsResponse resp;
    ASSERT_TRUE(stub_->ListConnections(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.conns_size(), 1);
  }
}

// 验证：标签数与重启后实际注册表一致，目录读取不依赖数据库，连接落盘不包含派生字段。
TEST_F(DataCenterGrpcServiceTest, ListConnectionsReportsRegisteredTagCountsWithoutPersistingThem) {
  const auto connection = GetOrCreateConnection("IEC104", "主站");
  UpsertConnTags(connection.conn_id(), {"甲", "乙", "甲"});
  DataCenter::DataCenterStateStore store;
  DataCenterProto::DataCenterState persisted;
  ASSERT_TRUE(store.Load(&persisted).ok());
  ASSERT_EQ(persisted.connections().conns_size(), 1);
  EXPECT_FALSE(persisted.connections().conns(0).has_tag_count());

  DataCenter::DataCenterGrpcServiceImpl restored;
  ScopedDatabaseBlocker blocker;
  grpc::ServerContext context;
  DataCenterProto::Empty request;
  DataCenterProto::ListConnectionsResponse listed;
  ASSERT_TRUE(restored.ListConnections(&context, &request, &listed).ok());
  ASSERT_EQ(listed.conns_size(), 1);
  EXPECT_EQ(listed.conns(0).conn_id(), connection.conn_id());
  EXPECT_EQ(listed.conns(0).tag_count(), 2u);
}

// 验证：按实际查询结果比对跨端固定样本，命中只返回标志，过滤、长度错误和同条数改点都不会误用旧路由。
TEST_F(DataCenterGrpcServiceTest, ListRoutesChecksDigestOfExactFilteredResponse) {
  const auto src = GetOrCreateConnection("A", "a");
  const auto dst = GetOrCreateConnection("B", "b");
  ASSERT_EQ(src.conn_id(), 1u);
  ASSERT_EQ(dst.conn_id(), 2u);
  UpsertRoutes({{1, "x", 2, "y"}});
  // 与上位机共用的单条路由响应编码，包含两个连接编号、稳定主键和标签。
  const std::string wire = "\x0a\x1a\x0a\x0b\x08\x01\x12\x01\x78\x1a\x01\x41\x22\x01\x61"
                           "\x12\x0b\x08\x02\x12\x01\x79\x1a\x01\x42\x22\x01\x62";
  unsigned char digest[SHA256_DIGEST_LENGTH];
  ASSERT_NE(SHA256(reinterpret_cast<const unsigned char*>(wire.data()), wire.size(), digest), nullptr);
  const std::string known(reinterpret_cast<const char*>(digest), sizeof(digest));
  const auto query = [&](const std::string& hash, const std::string& srcTag = "") {
    grpc::ClientContext context;
    DataCenterProto::ListRoutesRequest request;
    request.set_known_routes_sha256(hash);
    request.set_src_tag(srcTag);
    DataCenterProto::ListRoutesResponse result;
    const auto status = stub_->ListRoutes(&context, request, &result);
    EXPECT_TRUE(status.ok()) << status.error_message();
    return result;
  };
  {
    ScopedDatabaseBlocker blocker;
    const auto matched = query(known);
    EXPECT_TRUE(matched.not_modified());
    EXPECT_TRUE(matched.routes().empty());
    EXPECT_EQ(query("").SerializeAsString(), wire);
    EXPECT_EQ(query(known.substr(0, 31)).SerializeAsString(), wire);
    EXPECT_EQ(query(known + "x").SerializeAsString(), wire);
  }

  UpsertRoutes({{1, "z", 2, "y"}, {1, "x", 2, "y"}});
  EXPECT_TRUE(query(known, "x").not_modified());
  const auto full = query(known);
  EXPECT_FALSE(full.not_modified());
  ASSERT_EQ(full.routes_size(), 2);
  EXPECT_EQ(full.routes(0).src().tag(), "x");
  EXPECT_EQ(full.routes(1).src().tag(), "z");
  const auto changed = query(known, "z");
  EXPECT_FALSE(changed.not_modified());
  ASSERT_EQ(changed.routes_size(), 1);
  EXPECT_EQ(changed.routes(0).src().tag(), "z");
}

// 验证：空路由表只有收到空字节串的正确摘要时才省略回读，旧请求仍按正常空表处理。
TEST_F(DataCenterGrpcServiceTest, ListRoutesDistinguishesEmptyTableFromDigestMatch) {
  DataCenterProto::ListRoutesRequest request;
  DataCenterProto::ListRoutesResponse response;
  grpc::ClientContext emptyContext;
  ASSERT_TRUE(stub_->ListRoutes(&emptyContext, request, &response).ok());
  EXPECT_FALSE(response.not_modified());
  EXPECT_TRUE(response.routes().empty());

  request.set_known_routes_sha256("\xe3\xb0\xc4\x42\x98\xfc\x1c\x14\x9a\xfb\xf4\xc8\x99\x6f\xb9\x24"
                                  "\x27\xae\x41\xe4\x64\x9b\x93\x4c\xa4\x95\x99\x1b\x78\x52\xb8\x55", 32);
  grpc::ClientContext matchedContext;
  ASSERT_TRUE(stub_->ListRoutes(&matchedContext, request, &response).ok());
  EXPECT_TRUE(response.not_modified());
  EXPECT_TRUE(response.routes().empty());
}

// 验证：三个路由配置查询均可在客户端声明 gzip 能力后读取大响应，解码后的内容与原查询相同。
TEST_F(DataCenterGrpcServiceTest, RouteEditorReadsPreserveLargeResponsesWithGzipOptIn) {
  const auto src = GetOrCreateConnection("AGC", std::string(4096, 'a'));
  const auto dst = GetOrCreateConnection("IEC104", "主站");
  UpsertConnTags(src.conn_id(), {"源点"});
  UpsertRoutes({{src.conn_id(), "源点", dst.conn_id(), "目标点"}});
  const auto compare = [](auto plain, auto read) {
    grpc::ClientContext plainContext;
    ASSERT_TRUE(read(&plainContext, &plain).ok());
    ASSERT_GE(plain.ByteSizeLong(), 4096u);
    grpc::ClientContext gzipContext;
    gzipContext.AddMetadata("x-msk-accept-gzip", "1");
    decltype(plain) compressed;
    ASSERT_TRUE(read(&gzipContext, &compressed).ok());
    EXPECT_EQ(compressed.SerializeAsString(), plain.SerializeAsString());
  };
  compare(DataCenterProto::ListConnectionsResponse{}, [&](auto* context, auto* result) {
    return stub_->ListConnections(context, {}, result);
  });
  DataCenterProto::GetConnTagsRequest tags;
  tags.set_conn_id(src.conn_id());
  compare(DataCenterProto::ConnTags{}, [&](auto* context, auto* result) {
    return stub_->GetConnTags(context, tags, result);
  });
  compare(DataCenterProto::ListRoutesResponse{}, [&](auto* context, auto* result) {
    return stub_->ListRoutes(context, {}, result);
  });
}

// 验证：Subscribe(snapshot=true) 会先推送快照；并按 tags 过滤实时更新；DeleteConnection 会关闭订阅流（best-effort）。
TEST_F(DataCenterGrpcServiceTest, PublishSubscribeSnapshotFilteringAndDeleteConnectionClosesStream) {
  const auto src = GetOrCreateConnection("ModbusRTU", "src");
  const auto dst = GetOrCreateConnection("IEC104", "dst");

  UpsertConnTags(src.conn_id(), {"A", "C"});
  UpsertConnTags(dst.conn_id(), {"B", "D"});

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetConnTagsRequest req;
    req.set_conn_id(dst.conn_id());
    DataCenterProto::ConnTags resp;
    auto status = stub_->GetConnTags(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(resp.conn_id(), dst.conn_id());
  }

  UpsertRoutes({
      {src.conn_id(), "A", dst.conn_id(), "B"},
      {src.conn_id(), "C", dst.conn_id(), "D"},
  });

  {
    grpc::ClientContext ctx;
    DataCenterProto::ListRoutesRequest req;
    req.set_dst_conn_id(dst.conn_id());
    DataCenterProto::ListRoutesResponse resp;
    auto status = stub_->ListRoutes(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    ASSERT_EQ(resp.routes_size(), 2);
    EXPECT_EQ(resp.routes(0).src().module_name(), "ModbusRTU");
    EXPECT_EQ(resp.routes(0).src().conn_name(), "src");
    EXPECT_EQ(resp.routes(0).dst().module_name(), "IEC104");
    EXPECT_EQ(resp.routes(0).dst().conn_name(), "dst");
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(src.conn_id());
    req.set_tag("A");
    req.mutable_value()->set_int_value(10);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }
  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(src.conn_id());
    req.set_tag("C");
    req.mutable_value()->set_int_value(30);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(dst.conn_id());
    DataCenterProto::GetLatestResponse resp;
    auto status = stub_->GetLatest(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    ASSERT_EQ(resp.updates_size(), 2);
    EXPECT_EQ(resp.updates(0).dst_tag(), "B");
    EXPECT_EQ(resp.updates(0).value().int_value(), 10);
    EXPECT_EQ(resp.updates(1).dst_tag(), "D");
    EXPECT_EQ(resp.updates(1).value().int_value(), 30);
  }

  grpc::ClientContext subCtx;
  subCtx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::SubscribeRequest subReq;
  subReq.set_conn_id(dst.conn_id());
  subReq.add_tags("B");
  subReq.set_snapshot(true);
  auto reader = stub_->Subscribe(&subCtx, subReq);

  DataCenterProto::PointUpdate snap;
  ASSERT_TRUE(reader->Read(&snap));
  EXPECT_EQ(snap.dst_conn_id(), dst.conn_id());
  EXPECT_EQ(snap.dst_tag(), "B");
  EXPECT_EQ(snap.value().int_value(), 10);

  {
    grpc::ClientContext ctx;
    DataCenterProto::BatchPublishRequest req;
    auto* p1 = req.add_points();
    p1->set_conn_id(src.conn_id());
    p1->set_tag("A");
    p1->mutable_value()->set_int_value(20);
    auto* p2 = req.add_points();
    p2->set_conn_id(src.conn_id());
    p2->set_tag("C");
    p2->mutable_value()->set_int_value(40);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->BatchPublish(&ctx, req, &resp).ok());
  }

  DataCenterProto::PointUpdate update;
  ASSERT_TRUE(reader->Read(&update));
  EXPECT_EQ(update.dst_conn_id(), dst.conn_id());
  EXPECT_EQ(update.dst_tag(), "B");
  EXPECT_EQ(update.value().int_value(), 20);

  {
    grpc::ClientContext ctx;
    DataCenterProto::DeleteConnectionRequest req;
    req.mutable_key()->set_module_name("IEC104");
    req.mutable_key()->set_conn_name("dst");
    DataCenterProto::Empty resp;
    auto status = stub_->DeleteConnection(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
  }

  DataCenterProto::PointUpdate ignored;
  EXPECT_FALSE(reader->Read(&ignored));
  auto finishStatus = reader->Finish();
  EXPECT_TRUE(finishStatus.ok()) << finishStatus.error_message();
}

// 验证：多个源连接映射到同一目标点时，订阅流按 DataCenter 处理顺序逐条投递。
TEST_F(DataCenterGrpcServiceTest, MultiSourceRouteToSameTargetPreservesPublishOrder) {
  const auto srcA = GetOrCreateConnection("IEC104", "src-a");
  const auto srcB = GetOrCreateConnection("IEC104", "src-b");
  const auto dst = GetOrCreateConnection("IEC104", "dst");

  UpsertConnTags(srcA.conn_id(), {"A"});
  UpsertConnTags(srcB.conn_id(), {"A"});
  UpsertConnTags(dst.conn_id(), {"Y"});
  UpsertRoutes({
      {srcA.conn_id(), "A", dst.conn_id(), "Y"},
      {srcB.conn_id(), "A", dst.conn_id(), "Y"},
  });

  // 先写入哨兵值，随后通过快照读取确认订阅服务端已经完成注册，
  // 避免订阅尚未注册时首条发布被竞态丢弃。
  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(srcA.conn_id());
    req.set_tag("A");
    req.mutable_value()->set_int_value(0);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }

  grpc::ClientContext subCtx;
  subCtx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::SubscribeRequest subReq;
  subReq.set_conn_id(dst.conn_id());
  subReq.add_tags("Y");
  subReq.set_snapshot(true);
  auto reader = stub_->Subscribe(&subCtx, subReq);

  DataCenterProto::PointUpdate snapshot;
  ASSERT_TRUE(reader->Read(&snapshot));
  EXPECT_EQ(snapshot.src_conn_id(), srcA.conn_id());
  EXPECT_EQ(snapshot.dst_conn_id(), dst.conn_id());
  EXPECT_EQ(snapshot.dst_tag(), "Y");
  EXPECT_EQ(snapshot.value().int_value(), 0);

  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(srcA.conn_id());
    req.set_tag("A");
    req.mutable_value()->set_int_value(1);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }
  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(srcB.conn_id());
    req.set_tag("A");
    req.mutable_value()->set_int_value(2);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }

  DataCenterProto::PointUpdate first;
  ASSERT_TRUE(reader->Read(&first));
  EXPECT_EQ(first.src_conn_id(), srcA.conn_id());
  EXPECT_EQ(first.dst_conn_id(), dst.conn_id());
  EXPECT_EQ(first.dst_tag(), "Y");
  EXPECT_EQ(first.value().int_value(), 1);

  DataCenterProto::PointUpdate second;
  ASSERT_TRUE(reader->Read(&second));
  EXPECT_EQ(second.src_conn_id(), srcB.conn_id());
  EXPECT_EQ(second.dst_conn_id(), dst.conn_id());
  EXPECT_EQ(second.dst_tag(), "Y");
  EXPECT_EQ(second.value().int_value(), 2);

  subCtx.TryCancel();
  EXPECT_FALSE(reader->Read(&second));
  const auto finishStatus = reader->Finish();
  EXPECT_TRUE(finishStatus.ok() || finishStatus.error_code() == grpc::StatusCode::CANCELLED)
      << finishStatus.error_message();
}

// 验证：只实现普通命令的旧控制模块不会收到上位机调节，拒绝时提示升级且不写入缓存。
TEST_F(DataCenterGrpcServiceTest, UpperSetpointNeverFallsBackToLegacyExecutor) {
  QualityRecordingCommandExecutor executor;
  auto server = StartExecutor("AGC", executor);
  ASSERT_NE(server, nullptr);
  const auto group = GetOrCreateConnection("AGC", "旧有功组");
  UpsertConnTags(group.conn_id(), {"调节"});
  const auto rejected = ExecuteSetpoint(MakeSetpoint(group));
  EXPECT_EQ(rejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_NE(rejected.reason().find("升级"), std::string::npos);
  EXPECT_NE(rejected.reason().find("AGC"), std::string::npos);
  EXPECT_TRUE(executor.Requests().empty());
  EXPECT_EQ(CommandCache(group.conn_id()).updates_size(), 0);
}

// 验证：无路由也能下发，独立来源、绝对量和增量换算正确；路由不能改写目标，拒绝或错误回执保留原缓存。
TEST_F(DataCenterGrpcServiceTest, UpperSetpointBindsGroupWithoutRoutingAndCachesOnlyAcceptedRawInput) {
  BoundAgvcExecutor<QualityRecordingCommandExecutor> executor;
  auto server = StartExecutor("AGC", executor);
  ASSERT_NE(server, nullptr);
  const auto group = GetOrCreateConnection("AGC", "有功甲");
  UpsertConnTags(group.conn_id(), {"调节"});
  auto request = MakeSetpoint(group);
  ASSERT_EQ(ExecuteSetpoint(request).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto received = executor.Requests();
  ASSERT_EQ(received.size(), 1u);
  const auto& command = received.front();
  EXPECT_EQ(command.src().module_name(), "MskDSPUpper");
  EXPECT_EQ(command.src().conn_name(), "手动调节");
  EXPECT_EQ(command.src().conn_id(), 0u);
  EXPECT_EQ(command.src().tag(), "上位机调节");
  EXPECT_EQ(command.dst().SerializeAsString(), request.dst().SerializeAsString());
  EXPECT_EQ(command.agvc_setpoint_spec().SerializeAsString(), request.spec().SerializeAsString());
  EXPECT_EQ(command.request_id(), request.request_id());
  EXPECT_EQ(command.timeout_ms(), 8000u);
  EXPECT_GT(command.ts_ms(), 0);
  EXPECT_EQ(command.quality(), DataCenterProto::QUALITY_GOOD);
  EXPECT_EQ(command.value().decimal_value(), "15.25000000000000000000");
  const auto first = CommandCache(group.conn_id());
  ASSERT_EQ(first.updates_size(), 1);
  EXPECT_EQ(first.updates(0).src_conn_id(), 0u);
  EXPECT_EQ(first.updates(0).src_tag(), command.src().tag());
  EXPECT_EQ(first.updates(0).ts_ms(), command.ts_ms());
  EXPECT_EQ(first.updates(0).value().decimal_value(), command.value().decimal_value());
  grpc::ClientContext connectionsContext;
  DataCenterProto::ListConnectionsResponse connections;
  ASSERT_TRUE(stub_->ListConnections(&connectionsContext, {}, &connections).ok());
  EXPECT_EQ(connections.conns_size(), 1);

  const auto other = GetOrCreateConnection("AGC", "有功乙");
  const auto unrelated = GetOrCreateConnection("MskDSPUpper", "手动调节");
  UpsertConnTags(other.conn_id(), {"调节"});
  UpsertConnTags(unrelated.conn_id(), {"上位机调节"});
  UpsertRoutes({{unrelated.conn_id(), "上位机调节", other.conn_id(), "调节"}});
  request.mutable_spec()->set_delta(true);
  request.set_engineering_value_decimal("-35e-1");
  request.set_request_id("上位机乙");
  ASSERT_EQ(ExecuteSetpoint(request).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto latest = CommandCache(group.conn_id());
  ASSERT_EQ(latest.updates_size(), 1);
  EXPECT_EQ(latest.updates(0).value().decimal_value(), "-1.75000000000000000000");
  EXPECT_EQ(CommandCache(other.conn_id()).updates_size(), 0);
  grpc::ClientContext routesContext;
  DataCenterProto::ListRoutesResponse routes;
  ASSERT_TRUE(stub_->ListRoutes(&routesContext, {}, &routes).ok());
  ASSERT_EQ(routes.routes_size(), 1);
  EXPECT_EQ(routes.routes(0).dst().conn_id(), other.conn_id());

  DataCenterProto::ExecuteCommandResponse reply;
  reply.set_status(DataCenterProto::COMMAND_REJECTED);
  reply.set_reject_code(DataCenterProto::COMMAND_REJECT_BELOW_LOWER_LIMIT);
  reply.set_reason("低于可调下限");
  executor.ReplyNext(reply);
  request.set_engineering_value_decimal("-100");
  request.set_request_id("上位机丙");
  const auto rejected = ExecuteSetpoint(request);
  EXPECT_EQ(rejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(rejected.reject_code(), DataCenterProto::COMMAND_REJECT_BELOW_LOWER_LIMIT);
  EXPECT_EQ(rejected.reason(), "低于可调下限");
  EXPECT_EQ(CommandCache(group.conn_id()).SerializeAsString(), latest.SerializeAsString());
  reply.Clear();
  reply.set_status(DataCenterProto::COMMAND_ACCEPTED);
  *reply.mutable_dst() = request.dst();
  reply.mutable_dst()->set_conn_id(other.conn_id());
  executor.ReplyNext(reply);
  request.set_request_id("上位机丁");
  EXPECT_EQ(ExecuteSetpoint(request).status(), DataCenterProto::COMMAND_INTERNAL_ERROR);
  EXPECT_EQ(CommandCache(group.conn_id()).SerializeAsString(), latest.SerializeAsString());
}

// 验证：非法模块、过期绑定、参数伪造和非精确工程量在调用前被拒绝，电压仅允许绝对量且零倍率按一处理。
TEST_F(DataCenterGrpcServiceTest, UpperSetpointChecksBindingTypeAndExactConversionBeforeDispatch) {
  BoundAgvcExecutor<QualityRecordingCommandExecutor> executor;
  auto server = StartExecutor("AVC", executor);
  ASSERT_NE(server, nullptr);
  const auto group = GetOrCreateConnection("AVC", "无功甲");
  const auto source = GetOrCreateConnection("IEC104", "主站");
  UpsertConnTags(group.conn_id(), {"调节"});
  UpsertConnTags(source.conn_id(), {"遥调"});
  UpsertRoutes({{source.conn_id(), "遥调", group.conn_id(), "调节"}});
  auto request = MakeSetpoint(group);
  const auto invalid = [&](auto change) {
    auto bad = request;
    change(bad);
    ExecuteSetpoint(bad, grpc::StatusCode::INVALID_ARGUMENT);
  };
  invalid([](auto& r) { r.mutable_dst()->set_module_name("ModbusRTU"); });
  invalid([](auto& r) { r.mutable_dst()->set_conn_id(0); });
  invalid([](auto& r) { r.clear_request_id(); });
  invalid([](auto& r) { r.mutable_spec()->set_kind(DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER); });
  invalid([](auto& r) { r.set_engineering_value_decimal("true"); });
  invalid([](auto& r) { r.set_engineering_value_decimal("1e-21"); });
  invalid([](auto& r) { r.set_engineering_value_decimal("10.500000000000000000001"); });
  invalid([](auto& r) {
    r.mutable_spec()->set_scale_decimal("3");
    r.set_engineering_value_decimal("3");
  });
  auto stale = request;
  stale.mutable_dst()->set_conn_id(source.conn_id());
  EXPECT_EQ(ExecuteSetpoint(stale).status(), DataCenterProto::COMMAND_REJECTED);
  stale = request;
  stale.mutable_dst()->set_tag("已删除命令点");
  EXPECT_EQ(ExecuteSetpoint(stale).status(), DataCenterProto::COMMAND_REJECTED);
  DataCenterProto::ExecuteCommandRequest forged;
  forged.mutable_src()->set_conn_id(source.conn_id());
  forged.mutable_src()->set_tag("遥调");
  forged.mutable_value()->set_decimal_value("7");
  *forged.mutable_agvc_setpoint_spec() = request.spec();
  grpc::ClientContext context;
  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_EQ(stub_->ExecuteCommand(&context, forged, &response).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  request.mutable_spec()->set_kind(DataCenterProto::AgvcSetpointSpec::VOLTAGE);
  request.mutable_spec()->set_unit("kV");
  invalid([](auto& r) { r.mutable_spec()->set_delta(true); });
  EXPECT_TRUE(executor.Requests().empty());
  EXPECT_EQ(CommandCache(group.conn_id()).updates_size(), 0);
  request.mutable_spec()->set_scale_decimal("0");
  // 旧配置允许保留 20 位以外的尾数，按模块读取配置的同一规则解析。
  request.mutable_spec()->set_offset_decimal("2.000000000000000000001");
  request.set_engineering_value_decimal("10.50000000000000000001");
  ASSERT_EQ(ExecuteSetpoint(request).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto received = executor.Requests();
  ASSERT_EQ(received.size(), 1u);
  EXPECT_EQ(received.front().value().decimal_value(), "8.50000000000000000001");
}

// 验证：同一控制组上的主站和上位机调节串行执行，后接受的命令覆盖目的端缓存。
TEST_F(DataCenterGrpcServiceTest, UpperSetpointSharesCommandLaneWithRoutedCommands) {
  BoundAgvcExecutor<OrderedCommandExecutor> executor;
  auto server = StartExecutor("AVC", executor);
  ASSERT_NE(server, nullptr);
  const auto group = GetOrCreateConnection("AVC", "无功组");
  const auto source = GetOrCreateConnection("IEC104", "主站");
  UpsertConnTags(group.conn_id(), {"调节"});
  UpsertConnTags(source.conn_id(), {"遥调"});
  UpsertRoutes({{source.conn_id(), "遥调", group.conn_id(), "调节"}});
  auto first = std::async(std::launch::async, [&]() {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
    DataCenterProto::ExecuteCommandRequest request;
    request.mutable_src()->set_conn_id(source.conn_id());
    request.mutable_src()->set_tag("遥调");
    request.mutable_value()->set_decimal_value("12");
    request.set_request_id("主站甲");
    request.set_timeout_ms(5000);
    DataCenterProto::ExecuteCommandResponse response;
    EXPECT_TRUE(stub_->ExecuteCommand(&context, request, &response).ok());
    return response.status();
  });
  EXPECT_TRUE(executor.waitForCount(1, std::chrono::seconds(2)));
  auto second = std::async(std::launch::async, [&]() { return ExecuteSetpoint(MakeSetpoint(group)); });
  EXPECT_FALSE(executor.waitForCount(2, std::chrono::milliseconds(200)));
  executor.releaseFirst();
  EXPECT_EQ(first.get(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(second.get().status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(executor.requestIds(), (std::vector<std::string>{"主站甲", "上位机甲"}));
  const auto latest = CommandCache(group.conn_id());
  ASSERT_EQ(latest.updates_size(), 1);
  EXPECT_EQ(latest.updates(0).src_tag(), "上位机调节");
}

// 验证：在途期间撤销命令点，已送达命令报告结果未确认，排队命令被拒绝，两者都不写缓存。
TEST_F(DataCenterGrpcServiceTest, UpperSetpointRechecksBindingAfterQueueAndBeforeCache) {
  BoundAgvcExecutor<OrderedCommandExecutor> executor;
  auto server = StartExecutor("AGC", executor);
  ASSERT_NE(server, nullptr);
  const auto group = GetOrCreateConnection("AGC", "有功组");
  UpsertConnTags(group.conn_id(), {"调节"});
  auto first = std::async(std::launch::async, [&]() { return ExecuteSetpoint(MakeSetpoint(group)); });
  EXPECT_TRUE(executor.waitForCount(1, std::chrono::seconds(2)));
  auto second = std::async(std::launch::async, [&]() {
    auto request = MakeSetpoint(group);
    request.set_request_id("上位机乙");
    return ExecuteSetpoint(request);
  });
  EXPECT_FALSE(executor.waitForCount(2, std::chrono::milliseconds(200)));
  UpsertConnTags(group.conn_id(), {"其他点"});
  executor.releaseFirst();
  EXPECT_EQ(first.get().status(), DataCenterProto::COMMAND_INTERNAL_ERROR);
  EXPECT_EQ(second.get().status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(executor.requestIds().size(), 1u);
  EXPECT_EQ(CommandCache(group.conn_id()).updates_size(), 0);
}

// 验证：多个源连接对同一目标连接执行同步命令时，目标模块按 DataCenter 顺序串行接收。
TEST_F(DataCenterGrpcServiceTest, MultiSourceCommandsToSameTargetAreSerialized) {
  std::filesystem::create_directories("socket");
  const auto targetSocket = std::filesystem::absolute("socket/IEC61850.sock").string();

  OrderedCommandExecutor targetService;
  grpc::ServerBuilder targetBuilder;
  targetBuilder.RegisterService(&targetService);
  targetBuilder.AddListeningPort("unix:" + targetSocket,
                                 grpc::InsecureServerCredentials());
  auto targetServer = targetBuilder.BuildAndStart();
  ASSERT_NE(targetServer, nullptr);

  const auto sourceA = GetOrCreateConnection("IEC104", "command-source-a");
  const auto sourceB = GetOrCreateConnection("IEC104", "command-source-b");
  const auto target = GetOrCreateConnection("IEC61850", "command-target");
  UpsertConnTags(sourceA.conn_id(), {"CommandA"});
  UpsertConnTags(sourceB.conn_id(), {"CommandB"});
  UpsertConnTags(target.conn_id(), {"Command"});
  UpsertStableRoutes({
      {"IEC104", "command-source-a", "CommandA", "IEC61850", "command-target", "Command"},
      {"IEC104", "command-source-b", "CommandB", "IEC61850", "command-target", "Command"},
  });

  DataCenterProto::ExecuteCommandRequest firstRequest;
  firstRequest.mutable_src()->set_conn_id(sourceA.conn_id());
  firstRequest.mutable_src()->set_tag("CommandA");
  firstRequest.mutable_value()->set_bool_value(true);
  firstRequest.set_request_id("command-a");
  firstRequest.set_timeout_ms(10000);
  grpc::ClientContext firstContext;
  firstContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::ExecuteCommandResponse firstResponse;
  auto firstCall = std::async(std::launch::async, [&]() {
    return stub_->ExecuteCommand(&firstContext, firstRequest, &firstResponse);
  });

  ASSERT_TRUE(targetService.waitForCount(1, std::chrono::seconds(2)));

  DataCenterProto::ExecuteCommandRequest secondRequest;
  secondRequest.mutable_src()->set_conn_id(sourceB.conn_id());
  secondRequest.mutable_src()->set_tag("CommandB");
  secondRequest.mutable_value()->set_bool_value(false);
  secondRequest.set_request_id("command-b");
  secondRequest.set_timeout_ms(10000);
  grpc::ClientContext secondContext;
  secondContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::ExecuteCommandResponse secondResponse;
  auto secondCall = std::async(std::launch::async, [&]() {
    return stub_->ExecuteCommand(&secondContext, secondRequest, &secondResponse);
  });

  EXPECT_FALSE(targetService.waitForCount(2, std::chrono::milliseconds(200)));
  targetService.releaseFirst();

  ASSERT_EQ(firstCall.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  ASSERT_TRUE(firstCall.get().ok());
  ASSERT_EQ(secondCall.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  ASSERT_TRUE(secondCall.get().ok());
  EXPECT_EQ(firstResponse.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(secondResponse.status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto requestIds = targetService.requestIds();
  ASSERT_EQ(requestIds.size(), 2u);
  EXPECT_EQ(requestIds[0], "command-a");
  EXPECT_EQ(requestIds[1], "command-b");

  targetServer->Shutdown();
}

// 验证：订阅流结束与删除目标连接并发发生时，收尾锁顺序一致且不会死锁。
TEST_F(DataCenterGrpcServiceTest, SubscribeCleanupConcurrentWithDeleteConnectionDoesNotDeadlock) {
  const auto src = GetOrCreateConnection("IEC104", "src-cleanup");
  const auto dst = GetOrCreateConnection("IEC104", "dst-cleanup");
  UpsertConnTags(src.conn_id(), {"A"});
  UpsertConnTags(dst.conn_id(), {"Y"});
  UpsertRoutes({{src.conn_id(), "A", dst.conn_id(), "Y"}});

  {
    grpc::ClientContext publishCtx;
    DataCenterProto::PublishRequest publishReq;
    publishReq.set_conn_id(src.conn_id());
    publishReq.set_tag("A");
    publishReq.mutable_value()->set_int_value(1);
    DataCenterProto::Empty publishResp;
    ASSERT_TRUE(stub_->Publish(&publishCtx, publishReq, &publishResp).ok());
  }

  grpc::ClientContext subCtx;
  subCtx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  DataCenterProto::SubscribeRequest subReq;
  subReq.set_conn_id(dst.conn_id());
  subReq.add_tags("Y");
  subReq.set_snapshot(true);
  auto reader = stub_->Subscribe(&subCtx, subReq);

  auto readFuture = std::async(std::launch::async, [&reader]() {
    DataCenterProto::PointUpdate update;
    return reader->Read(&update);
  });

  if (readFuture.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
    subCtx.TryCancel();
    ADD_FAILURE() << "订阅快照未在期限内到达";
    EXPECT_TRUE(readFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    return;
  }
  ASSERT_TRUE(readFuture.get());

  auto endFuture = std::async(std::launch::async, [&reader]() {
    DataCenterProto::PointUpdate update;
    return reader->Read(&update);
  });

  grpc::ClientContext deleteCtx;
  DataCenterProto::DeleteConnectionRequest deleteReq;
  deleteReq.mutable_key()->set_module_name("IEC104");
  deleteReq.mutable_key()->set_conn_name("dst-cleanup");
  DataCenterProto::Empty deleteResp;
  const auto deleteStatus = stub_->DeleteConnection(&deleteCtx, deleteReq, &deleteResp);
  ASSERT_TRUE(deleteStatus.ok()) << deleteStatus.error_message();

  if (endFuture.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
    subCtx.TryCancel();
    ADD_FAILURE() << "删除连接后订阅流未在期限内结束";
    EXPECT_TRUE(endFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    return;
  }
  EXPECT_FALSE(endFuture.get());
  EXPECT_TRUE(reader->Finish().ok());
}

// 验证：gRPC 路由接口支持稳定连接主键配置，ListRoutes 会返回当前 conn_id 与稳定字段。
TEST_F(DataCenterGrpcServiceTest, StableRoutesCanBeConfiguredAndListedThroughGrpc) {
  const auto src = GetOrCreateConnection("DLT645", "meter-1");
  const auto dst = GetOrCreateConnection("IEC104", "upper");

  UpsertConnTags(src.conn_id(), {"A相电压"});
  UpsertConnTags(dst.conn_id(), {"Uab"});
  UpsertStableRoutes({
      {"DLT645", "meter-1", "A相电压", "IEC104", "upper", "Uab"},
  });

  grpc::ClientContext ctx;
  DataCenterProto::ListRoutesRequest req;
  req.set_src_conn_id(src.conn_id());
  DataCenterProto::ListRoutesResponse resp;
  auto status = stub_->ListRoutes(&ctx, req, &resp);
  ASSERT_TRUE(status.ok()) << status.error_message();
  ASSERT_EQ(resp.routes_size(), 1);
  EXPECT_EQ(resp.routes(0).src().conn_id(), src.conn_id());
  EXPECT_EQ(resp.routes(0).src().module_name(), "DLT645");
  EXPECT_EQ(resp.routes(0).src().conn_name(), "meter-1");
  EXPECT_EQ(resp.routes(0).src().tag(), "A相电压");
  EXPECT_EQ(resp.routes(0).dst().conn_id(), dst.conn_id());
  EXPECT_EQ(resp.routes(0).dst().module_name(), "IEC104");
  EXPECT_EQ(resp.routes(0).dst().conn_name(), "upper");
  EXPECT_EQ(resp.routes(0).dst().tag(), "Uab");
}

// 验证：DeleteRoutes 可删除指定路由，且不会再产生最新值缓存。
TEST_F(DataCenterGrpcServiceTest, DeleteRoutesRemovesRouteAndStopsLatestUpdates) {
  const auto src = GetOrCreateConnection("ModbusRTU", "src");
  const auto dst = GetOrCreateConnection("IEC104", "dst");

  UpsertRoutes({
      {src.conn_id(), "A", dst.conn_id(), "B"},
  });

  {
    grpc::ClientContext ctx;
    DataCenterProto::ListRoutesRequest req;
    req.set_dst_conn_id(dst.conn_id());
    DataCenterProto::ListRoutesResponse resp;
    ASSERT_TRUE(stub_->ListRoutes(&ctx, req, &resp).ok());
    ASSERT_EQ(resp.routes_size(), 1);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::DeleteRoutesRequest req;
    auto* route = req.add_routes();
    route->mutable_src()->set_conn_id(src.conn_id());
    route->mutable_src()->set_tag("A");
    route->mutable_dst()->set_conn_id(dst.conn_id());
    route->mutable_dst()->set_tag("B");
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->DeleteRoutes(&ctx, req, &resp).ok());
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::ListRoutesRequest req;
    req.set_dst_conn_id(dst.conn_id());
    DataCenterProto::ListRoutesResponse resp;
    ASSERT_TRUE(stub_->ListRoutes(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.routes_size(), 0);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(src.conn_id());
    req.set_tag("A");
    req.mutable_value()->set_int_value(123);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(dst.conn_id());
    DataCenterProto::GetLatestResponse resp;
    ASSERT_TRUE(stub_->GetLatest(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.updates_size(), 0);
  }
}

// 验证：GetSourceLatest 可通过 gRPC 读取未配置路由的源端最新值，并在连接不存在或删除后返回 NOT_FOUND。
TEST_F(DataCenterGrpcServiceTest, GetSourceLatestReturnsUnroutedPointAndRejectsMissingConnection) {
  const auto src = GetOrCreateConnection("DLT645", "meter-source");

  {
    grpc::ClientContext ctx;
    DataCenterProto::PublishRequest req;
    req.set_conn_id(src.conn_id());
    req.set_tag("正向有功电能");
    req.mutable_value()->set_double_value(123.45);
    req.set_ts_ms(123456);
    req.set_quality(DataCenterProto::QUALITY_GOOD);
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->Publish(&ctx, req, &resp).ok());
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetSourceLatestRequest req;
    req.set_conn_id(src.conn_id());
    DataCenterProto::GetSourceLatestResponse resp;
    auto status = stub_->GetSourceLatest(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    ASSERT_EQ(resp.updates_size(), 1);
    EXPECT_EQ(resp.updates(0).conn_id(), src.conn_id());
    EXPECT_EQ(resp.updates(0).tag(), "正向有功电能");
    EXPECT_DOUBLE_EQ(resp.updates(0).value().double_value(), 123.45);
    EXPECT_EQ(resp.updates(0).ts_ms(), 123456);
    EXPECT_EQ(resp.updates(0).quality(), DataCenterProto::QUALITY_GOOD);
    EXPECT_GT(resp.updates(0).sequence(), 0u);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetSourceLatestRequest req;
    req.set_conn_id(9999);
    DataCenterProto::GetSourceLatestResponse resp;
    auto status = stub_->GetSourceLatest(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::DeleteConnectionRequest req;
    req.mutable_key()->set_module_name("DLT645");
    req.mutable_key()->set_conn_name("meter-source");
    DataCenterProto::Empty resp;
    ASSERT_TRUE(stub_->DeleteConnection(&ctx, req, &resp).ok());
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::GetSourceLatestRequest req;
    req.set_conn_id(src.conn_id());
    DataCenterProto::GetSourceLatestResponse resp;
    auto status = stub_->GetSourceLatest(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
  }
}

// 验证：源端按视图顺序读取，序号单独变化不传，时间、品质和值分开更新，丢包重试不会漏更。
TEST_F(DataCenterGrpcServiceTest, VisibleSourceReturnsOnlyChangedFieldsAndRejectsStaleCursor) {
  const auto id = GetOrCreateConnection("ModbusRTU", "源连接").conn_id();
  PublishVisible(id, "A", 1, 100);
  PublishVisible(id, "B", 2, 100);
  PublishVisible(id, "隐藏点", 9, 100);
  DataCenterProto::ReadVisiblePointsRequest request;
  request.set_conn_id(id);
  for (auto tag : {"B", "C", "A"}) request.add_tags(tag);
  const auto first = ReadVisible(request);
  ASSERT_FALSE(first.cursor().empty());
  ASSERT_EQ(first.changes_size(), 2);
  EXPECT_EQ(first.changes(0).index(), 0u);
  EXPECT_EQ(first.changes(0).value().int_value(), 2);
  EXPECT_GT(first.changes(0).sequence(), first.changes(1).sequence());
  EXPECT_EQ(first.changes(1).index(), 2u);
  EXPECT_FALSE(first.changes(1).has_quality_flags());
  request.clear_tags();
  request.set_cursor(first.cursor());
  PublishVisible(id, "A", 1, 100);
  PublishVisible(id, "隐藏点", 10, 200);
  const auto unchanged = ReadVisible(request);
  EXPECT_EQ(unchanged.cursor(), first.cursor());
  EXPECT_TRUE(unchanged.changes().empty());
  EXPECT_TRUE(unchanged.times().empty());

  PublishVisible(id, "B", 2, 200);
  const auto timeOnly = ReadVisible(request);
  EXPECT_TRUE(timeOnly.changes().empty());
  ASSERT_EQ(timeOnly.times_size(), 1);
  EXPECT_EQ(timeOnly.times(0).index(), 0u);
  EXPECT_EQ(timeOnly.times(0).ts_ms(), 200);
  ASSERT_FALSE(timeOnly.cursor().empty());
  EXPECT_NE(timeOnly.cursor(), first.cursor());
  EXPECT_TRUE(ReadVisible(request).reset_required());

  request.set_cursor(timeOnly.cursor());
  PublishVisible(id, "C", 3, 200);
  PublishVisible(id, "A", 1, 100, 0u);
  const auto added = ReadVisible(request);
  ASSERT_EQ(added.changes_size(), 2);
  EXPECT_EQ(added.changes(0).index(), 1u);
  EXPECT_EQ(added.changes(1).index(), 2u);
  EXPECT_TRUE(added.changes(1).has_quality_flags());
  EXPECT_EQ(added.changes(1).quality_flags(), 0u);
  EXPECT_TRUE(added.times().empty());
  EXPECT_NE(added.cursor(), timeOnly.cursor());
  request.set_cursor(added.cursor());
  PublishVisible(id, "A", 1, 100, DataCenterProto::QUALITY_FLAG_INVALID);
  PublishVisible(id, "B", 4, 300);
  const auto changed = ReadVisible(request);
  ASSERT_EQ(changed.changes_size(), 2);
  EXPECT_EQ(changed.changes(0).value().int_value(), 4);
  EXPECT_EQ(changed.changes(0).ts_ms(), 300);
  EXPECT_EQ(changed.changes(1).quality(), DataCenterProto::QUALITY_BAD);
  EXPECT_TRUE(changed.times().empty());
}

// 验证：新客户端声明压缩能力后，大响应经真实 gRPC 通道解码出的内容与普通读取一致。
TEST_F(DataCenterGrpcServiceTest, VisibleLargeReadPreservesBytesWithGzipOptIn) {
  const auto id = GetOrCreateConnection("ModbusRTU", "大点值").conn_id();
  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(id);
  publish.set_tag("大报文");
  publish.mutable_value()->set_bytes_value(std::string(16384, 'x'));
  grpc::ClientContext writer;
  DataCenterProto::Empty empty;
  ASSERT_TRUE(stub_->Publish(&writer, publish, &empty).ok());

  DataCenterProto::ReadVisiblePointsRequest request;
  request.set_conn_id(id);
  request.add_tags("大报文");
  const auto plain = ReadVisible(request);
  ASSERT_EQ(plain.changes_size(), 1);
  grpc::ClientContext reader;
  reader.AddMetadata("x-msk-accept-gzip", "1");
  DataCenterProto::ReadVisiblePointsResponse result;
  ASSERT_TRUE(stub_->ReadVisiblePoints(&reader, request, &result).ok());
  ASSERT_EQ(result.changes_size(), 1);
  EXPECT_EQ(result.changes(0).SerializeAsString(), plain.changes(0).SerializeAsString());
}

// 验证：两个请求同时推进同一游标，只有一个取得变化；另一客户端不受影响。
TEST_F(DataCenterGrpcServiceTest, VisibleConcurrentRetriesDoNotConsumeAnotherClientsUpdates) {
  const auto id = GetOrCreateConnection("ModbusRTU", "并发读取").conn_id();
  DataCenterProto::ReadVisiblePointsRequest request;
  request.set_conn_id(id);
  request.add_tags("A");
  const auto first = ReadVisible(request);
  const auto other = ReadVisible(request);
  ASSERT_FALSE(first.cursor().empty());
  ASSERT_FALSE(other.cursor().empty());
  ASSERT_NE(first.cursor(), other.cursor());
  PublishVisible(id, "A", 42, 100);
  request.clear_tags();
  request.set_cursor(first.cursor());
  std::promise<void> start;
  auto gate = start.get_future().share();
  auto read = [&] {
    gate.wait();
    return ReadVisible(request);
  };
  auto left = std::async(std::launch::async, read);
  auto right = std::async(std::launch::async, read);
  start.set_value();
  const auto a = left.get();
  const auto b = right.get();
  ASSERT_NE(a.reset_required(), b.reset_required());
  const auto& applied = a.reset_required() ? b : a;
  ASSERT_EQ(applied.changes_size(), 1);
  EXPECT_EQ(applied.changes(0).value().int_value(), 42);
  EXPECT_NE(applied.cursor(), first.cursor());
  request.set_cursor(other.cursor());
  EXPECT_EQ(ReadVisible(request).changes_size(), 1);
}

// 验证：目的端按改写后的标签读取，删除来源后明确清空，删除视图连接后游标失效。
TEST_F(DataCenterGrpcServiceTest, VisibleDestinationReportsRemovalAndResetsAfterDeletion) {
  const auto src = GetOrCreateConnection("ModbusRTU", "源连接");
  const auto dst = GetOrCreateConnection("IEC104", "目的连接");
  UpsertRoutes({{src.conn_id(), "A", dst.conn_id(), "B"}});
  PublishVisible(src.conn_id(), "A", 42, 123);
  DataCenterProto::ReadVisiblePointsRequest request;
  request.set_destination(true);
  request.set_conn_id(dst.conn_id());
  request.add_tags("B");
  const auto first = ReadVisible(request);
  ASSERT_EQ(first.changes_size(), 1);
  EXPECT_EQ(first.changes(0).value().int_value(), 42);
  EXPECT_EQ(first.changes(0).sequence(), 0u);
  request.clear_tags();
  request.set_cursor(first.cursor());
  const auto erase = [&](const DataCenterProto::ConnectionInfo& connection) {
    grpc::ClientContext context;
    DataCenterProto::DeleteConnectionRequest deletion;
    deletion.mutable_key()->set_module_name(connection.module_name());
    deletion.mutable_key()->set_conn_name(connection.conn_name());
    DataCenterProto::Empty response;
    ASSERT_TRUE(stub_->DeleteConnection(&context, deletion, &response).ok());
  };
  erase(src);
  const auto removed = ReadVisible(request);
  ASSERT_EQ(removed.changes_size(), 1);
  EXPECT_TRUE(removed.changes(0).removed());
  EXPECT_FALSE(removed.changes(0).has_value());
  request.set_cursor(removed.cursor());
  EXPECT_TRUE(ReadVisible(request).changes().empty());
  erase(dst);
  EXPECT_TRUE(ReadVisible(request).reset_required());
  request.clear_cursor();
  request.add_tags("B");
  ReadVisible(request, grpc::StatusCode::NOT_FOUND);
}

// 验证：禁止空视图、重复或过多标签以及混用首屏与增量参数，游标绑定方向与连接。
TEST_F(DataCenterGrpcServiceTest, VisibleRequestsValidateShapeAndScope) {
  DataCenterProto::ReadVisiblePointsRequest request;
  const auto id = GetOrCreateConnection("ModbusRTU", "源连接").conn_id();
  request.add_tags("A");
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.set_conn_id(id);
  request.clear_tags();
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.add_tags("");
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.clear_tags();
  for (int i = 0; i < 512; ++i) request.add_tags(std::to_string(i));
  const auto first = ReadVisible(request);
  ASSERT_FALSE(first.cursor().empty());
  EXPECT_TRUE(first.changes().empty());
  request.add_tags("512");
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.clear_tags();
  request.add_tags("A");
  request.add_tags("A");
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.clear_tags();
  request.add_tags("A");
  request.set_cursor(first.cursor());
  ReadVisible(request, grpc::StatusCode::INVALID_ARGUMENT);
  request.clear_tags();
  request.set_destination(true);
  EXPECT_TRUE(ReadVisible(request).reset_required());
  request.set_destination(false);
  request.set_conn_id(id + 1);
  EXPECT_TRUE(ReadVisible(request).reset_required());
  request.set_conn_id(id);
  request.set_cursor("无效游标");
  EXPECT_TRUE(ReadVisible(request).reset_required());
}

// 验证：用可控时间检查闲置过期、容量淘汰和服务重建，超大结果可读但不占游标。
TEST(DataCenterVisiblePointsTest, BoundsRetainedViewsAndRequiresFreshSnapshots) {
  DataCenter::DataCenterCore core;
  std::mutex mutex;
  DataCenterProto::GetOrCreateConnectionRequest create;
  create.mutable_key()->set_module_name("ModbusRTU");
  create.mutable_key()->set_conn_name("测试");
  DataCenterProto::ConnectionInfo info;
  ASSERT_TRUE(core.GetOrCreateConnection(create, &info).ok());
  DataCenterProto::ReadVisiblePointsRequest request;
  request.set_conn_id(info.conn_id());
  request.add_tags("A");
  DataCenter::VisiblePointViews views;
  DataCenterProto::ReadVisiblePointsResponse response;
  auto now = std::chrono::steady_clock::now();
  auto read = [&] {
    response.Clear();
    ASSERT_TRUE(views.Read(request, &response, core, mutex, now).ok());
  };
  read();
  const auto oldest = response.cursor();
  for (int i = 0; i < 256; ++i) read();
  const auto newest = response.cursor();
  request.clear_tags();
  request.set_cursor(oldest);
  read();
  EXPECT_TRUE(response.reset_required());
  request.set_cursor(newest);
  DataCenter::VisiblePointViews restarted;
  response.Clear();
  ASSERT_TRUE(restarted.Read(request, &response, core, mutex, now).ok());
  EXPECT_TRUE(response.reset_required());
  now += std::chrono::seconds(59);
  read();
  EXPECT_FALSE(response.reset_required());
  now += std::chrono::seconds(60);
  read();
  EXPECT_TRUE(response.reset_required());

  request.clear_cursor();
  request.add_tags("A");
  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(info.conn_id());
  publish.set_tag("A");
  publish.mutable_value()->set_bytes_value(std::string(1024 * 1024, 'a'));
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(publish, &updates).ok());
  read();
  EXPECT_EQ(response.changes_size(), 1);
  EXPECT_TRUE(response.cursor().empty());

  // 不达到视图数上限时，合计字节超过预算也要淘汰最旧的游标。
  publish.mutable_value()->set_bytes_value(std::string(512 * 1024, 'b'));
  ASSERT_TRUE(core.Publish(publish, &updates).ok());
  read();
  const auto firstLarge = response.cursor();
  ASSERT_FALSE(firstLarge.empty());
  for (int i = 0; i < 32; ++i) read();
  const auto lastLarge = response.cursor();
  request.clear_tags();
  request.set_cursor(firstLarge);
  read();
  EXPECT_TRUE(response.reset_required());
  request.set_cursor(lastLarge);
  read();
  EXPECT_FALSE(response.reset_required());
  EXPECT_TRUE(response.changes().empty());
}

// 验证：DataCenter gRPC 吞吐量快照反映按路由生成的目的端点更新数。
TEST_F(DataCenterGrpcServiceTest, GetThroughputSnapshotReturnsRoutedUpdateCount) {
  const auto src = GetOrCreateConnection("测试源模块", "源连接");
  const auto dst = GetOrCreateConnection("测试目标模块", "目标连接");
  UpsertRoutes({{src.conn_id(), "A", dst.conn_id(), "B"}});

  grpc::ClientContext publishContext;
  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(src.conn_id());
  publish.set_tag("A");
  publish.mutable_value()->set_double_value(3.14);
  DataCenterProto::Empty publishResponse;
  ASSERT_TRUE(stub_->Publish(&publishContext, publish, &publishResponse).ok());

  grpc::ClientContext snapshotContext;
  DataCenterProto::ThroughputSnapshot snapshot;
  ASSERT_TRUE(stub_->GetThroughputSnapshot(&snapshotContext, DataCenterProto::Empty{}, &snapshot).ok());
  EXPECT_GT(snapshot.process_start_time_ms(), 0);
  EXPECT_GT(snapshot.updated_at_ms(), 0);
  ASSERT_FALSE(snapshot.samples().empty());
  uint64_t sampleTotal = 0;
  for (const auto &sample : snapshot.samples()) {
    sampleTotal += sample.routed_points_per_second();
  }
  EXPECT_EQ(sampleTotal, 1u);
  EXPECT_EQ(snapshot.peak_points_per_second(), 1u);
}

// 验证：Subscribe 对非法参数返回 INVALID_ARGUMENT。
TEST_F(DataCenterGrpcServiceTest, SubscribeRejectsInvalidArguments) {
  {
    grpc::ClientContext ctx;
    DataCenterProto::SubscribeRequest req;
    req.set_conn_id(0);
    req.set_snapshot(true);
    auto reader = stub_->Subscribe(&ctx, req);
    auto status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }

  {
    grpc::ClientContext ctx;
    DataCenterProto::SubscribeRequest req;
    req.set_conn_id(1);
    req.add_tags("");
    auto reader = stub_->Subscribe(&ctx, req);
    auto status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
}

// 验证：DataCenter 将上游截止时间传给 IEC61850 CommandExecutor，并把上游取消传播到目标服务。
TEST_F(DataCenterGrpcServiceTest, ExecuteCommandPropagatesDeadlineAndCancellation) {
  std::filesystem::create_directories("socket");
  const auto targetSocket = std::filesystem::absolute("socket/IEC61850.sock").string();

  BlockingCommandExecutor targetService;
  grpc::ServerBuilder targetBuilder;
  targetBuilder.RegisterService(&targetService);
  targetBuilder.AddListeningPort("unix:" + targetSocket,
                                 grpc::InsecureServerCredentials());
  auto targetServer = targetBuilder.BuildAndStart();
  ASSERT_NE(targetServer, nullptr);

  const auto source = GetOrCreateConnection("IEC104", "source");
  const auto target = GetOrCreateConnection("IEC61850", "ied");
  UpsertConnTags(source.conn_id(), {"Trip"});
  UpsertConnTags(target.conn_id(), {"Trip"});
  UpsertStableRoutes({
      {"IEC104", "source", "Trip", "IEC61850", "ied", "Trip"},
  });

  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_src()->set_conn_id(source.conn_id());
  request.mutable_src()->set_tag("Trip");
  request.mutable_value()->set_bool_value(true);
  request.set_timeout_ms(10000);

  grpc::ClientContext callerContext;
  const auto callerDeadline =
      std::chrono::system_clock::now() + std::chrono::seconds(5);
  callerContext.set_deadline(callerDeadline);
  DataCenterProto::ExecuteCommandResponse response;
  auto call = std::async(std::launch::async, [&]() {
    return stub_->ExecuteCommand(&callerContext, request, &response);
  });

  if (!targetService.waitForStarted(std::chrono::seconds(2))) {
    callerContext.TryCancel();
    targetServer->Shutdown();
    const auto failedStatus = call.get();
    ADD_FAILURE() << "目标CommandExecutor未在期限内收到请求: "
                  << failedStatus.error_message();
    return;
  }
  const auto targetDeadline = targetService.deadline();
  EXPECT_NE(targetDeadline, std::chrono::system_clock::time_point::max());
  EXPECT_LE(targetDeadline, callerDeadline + std::chrono::milliseconds(250));
  EXPECT_GE(targetDeadline, callerDeadline - std::chrono::milliseconds(250));

  callerContext.TryCancel();
  if (!targetService.waitForCancelled(std::chrono::seconds(2))) {
    targetServer->Shutdown();
    const auto failedStatus = call.get();
    ADD_FAILURE() << "目标CommandExecutor未在期限内收到取消: "
                  << failedStatus.error_message();
    return;
  }
  const auto status = call.get();
  EXPECT_EQ(status.error_code(), grpc::StatusCode::CANCELLED);

  targetServer->Shutdown();
}
