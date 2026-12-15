#pragma once

#include <gmock/gmock.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <grpcpp/client_context.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/support/client_interceptor.h>
#include <grpcpp/support/status.h>

#include "DataCenter_mock.grpc.pb.h"

struct ConnKey {
  std::string module;
  std::string conn;

  bool operator==(const ConnKey& other) const { return module == other.module && conn == other.conn; }
};

struct ConnKeyHash {
  std::size_t operator()(const ConnKey& k) const noexcept {
    std::hash<std::string> h;
    return h(k.module) ^ (h(k.conn) << 1);
  }
};

class FakeDataCenterState {
public:
  struct SubscriptionState {
    explicit SubscriptionState(uint32_t connIdIn, std::vector<std::string> tagsIn) :
        connId(connIdIn),
        tags(std::move(tagsIn)) {}

    bool Matches(const std::string& tag) const {
      return tags.empty() || std::find(tags.begin(), tags.end(), tag) != tags.end();
    }

    void Close(grpc::Status status = grpc::Status::OK) {
      {
        std::lock_guard<std::mutex> lock(mu);
        if (!closed) {
          closed = true;
          finishStatus = std::move(status);
          queue.clear();
        }
      }
      cv.notify_all();
    }

    uint32_t connId{0};
    std::vector<std::string> tags;
    mutable std::mutex mu;
    std::condition_variable cv;
    std::deque<DataCenterProto::PointUpdate> queue;
    bool closed{false};
    grpc::Status finishStatus;
  };

  // 只为测试建立未启动的 RPC 来观察公开取消钩子，不启动服务或发送网络请求。
  class CancellationBridge {
  public:
    class Interceptor final : public grpc::experimental::Interceptor {
    public:
      explicit Interceptor(std::weak_ptr<SubscriptionState> subscription) : subscription_(std::move(subscription)) {}

      void Intercept(grpc::experimental::InterceptorBatchMethods* methods) override {
        if (methods->QueryInterceptionHookPoint(grpc::experimental::InterceptionHookPoints::PRE_SEND_CANCEL)) {
          if (auto subscription = subscription_.lock()) {
            subscription->Close(grpc::Status(grpc::StatusCode::CANCELLED, "Fake 订阅已取消"));
          }
        }
        methods->Proceed();
      }

    private:
      std::weak_ptr<SubscriptionState> subscription_;
    };

    class InterceptorFactory final : public grpc::experimental::ClientInterceptorFactoryInterface {
    public:
      explicit InterceptorFactory(std::weak_ptr<SubscriptionState> subscription) : subscription_(std::move(subscription)) {}

      grpc::experimental::Interceptor* CreateClientInterceptor(grpc::experimental::ClientRpcInfo*) override {
        return new Interceptor(subscription_);
      }

    private:
      std::weak_ptr<SubscriptionState> subscription_;
    };

    CancellationBridge(grpc::ClientContext* context, const DataCenterProto::SubscribeRequest& request,
                       const std::shared_ptr<SubscriptionState>& subscription) : context_(context) {
      std::vector<std::unique_ptr<grpc::experimental::ClientInterceptorFactoryInterface>> factories;
      factories.push_back(std::make_unique<InterceptorFactory>(subscription));
      channel_ = grpc::experimental::CreateCustomChannelWithInterceptors(
          "localhost:0", grpc::InsecureChannelCredentials(), grpc::ChannelArguments{}, std::move(factories));
      auto stub = DataCenterProto::DataCenterService::NewStub(channel_);
      // Prepare 仅绑定 ClientContext 和取消拦截器；禁止调用 StartCall、Read 或 Finish。
      preparedReader_ = stub->PrepareAsyncSubscribe(context_, request, &queue_);
    }

    ~CancellationBridge() {
      context_->TryCancel();
      preparedReader_.reset();
      queue_.Shutdown();
      void* tag = nullptr;
      bool ok = false;
      while (queue_.Next(&tag, &ok)) {
      }
    }

  private:
    grpc::ClientContext* context_;
    std::shared_ptr<grpc::Channel> channel_;
    grpc::CompletionQueue queue_;
    std::unique_ptr<grpc::ClientAsyncReaderInterface<DataCenterProto::PointUpdate>> preparedReader_;
  };

  class FakePointUpdateReader : public grpc::ClientReaderInterface<DataCenterProto::PointUpdate> {
  public:
    explicit FakePointUpdateReader(std::shared_ptr<SubscriptionState> subscription,
                                   grpc::ClientContext* context = nullptr,
                                   const DataCenterProto::SubscribeRequest& request = {})
        : subscription_(std::move(subscription)) {
      if (context != nullptr) {
        cancellation_ = std::make_unique<CancellationBridge>(context, request, subscription_);
      }
    }

    ~FakePointUpdateReader() override { (void)Finish(); }

    bool Read(DataCenterProto::PointUpdate* msg) override {
      if (msg == nullptr) {
        return false;
      }
      std::unique_lock<std::mutex> lock(subscription_->mu);
      subscription_->cv.wait(lock, [&]() { return subscription_->closed || !subscription_->queue.empty(); });
      if (subscription_->closed) {
        return false;
      }
      *msg = std::move(subscription_->queue.front());
      subscription_->queue.pop_front();
      return true;
    }

    bool NextMessageSize(uint32_t* sz) override {
      if (sz == nullptr) {
        return false;
      }
      std::lock_guard<std::mutex> lock(subscription_->mu);
      if (subscription_->queue.empty()) {
        *sz = 0;
        return false;
      }
      *sz = static_cast<uint32_t>(subscription_->queue.front().ByteSizeLong());
      return true;
    }

    void WaitForInitialMetadata() override {}

    grpc::Status Finish() override {
      subscription_->Close();
      cancellation_.reset();
      std::lock_guard<std::mutex> lock(subscription_->mu);
      return subscription_->finishStatus;
    }

  private:
    std::shared_ptr<SubscriptionState> subscription_;
    std::unique_ptr<CancellationBridge> cancellation_;
  };

  ~FakeDataCenterState() { Close(); }

  // 显式模拟该连接当前订阅断流，保留连接与最新值以验证客户端重连。
  void CloseSubscriptions(uint32_t connId) {
    std::lock_guard<std::mutex> lock(mu_);
    closeSubscriptionsLocked(connId);
  }

  void Close() {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    for (const auto& [_, subscriptions] : subscriptionsByConnId_) {
      for (const auto& weak : subscriptions) {
        if (auto subscription = weak.lock()) {
          subscription->Close();
        }
      }
    }
    subscriptionsByConnId_.clear();
  }

  void AddConnection(uint32_t connId, std::string module, std::string conn) {
    std::lock_guard<std::mutex> lock(mu_);
    ConnKey key{.module = std::move(module), .conn = std::move(conn)};
    DataCenterProto::ConnectionInfo info;
    info.set_conn_id(connId);
    info.set_module_name(key.module);
    info.set_conn_name(key.conn);
    conns_[key] = info;
  }

  void RemoveConnection(const std::string& module, const std::string& conn) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = conns_.find(ConnKey{module, conn});
    if (it != conns_.end()) {
      closeSubscriptionsLocked(it->second.conn_id());
      conns_.erase(it);
    }
  }

  void SetNextConnId(uint32_t nextConnId) {
    std::lock_guard<std::mutex> lock(mu_);
    nextConnId_ = (nextConnId == 0) ? 1 : nextConnId;
  }

  void FailDeleteForConnName(std::string connName) {
    std::lock_guard<std::mutex> lock(mu_);
    failDeleteConnNames_.emplace(std::move(connName));
  }

  void AllowDeleteForConnName(const std::string& connName) {
    std::lock_guard<std::mutex> lock(mu_);
    failDeleteConnNames_.erase(connName);
  }

  void FailPublishForTag(std::string tag) {
    std::lock_guard<std::mutex> lock(mu_);
    failPublishTags_.emplace(std::move(tag));
  }

  void AllowPublishForTag(const std::string& tag) {
    std::lock_guard<std::mutex> lock(mu_);
    failPublishTags_.erase(tag);
  }

  size_t GetFailedPublishCount(uint32_t connId, const std::string& tag) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto connIt = failedPublishCountByConnId_.find(connId);
    if (connIt == failedPublishCountByConnId_.end()) {
      return 0;
    }
    auto tagIt = connIt->second.find(tag);
    return tagIt == connIt->second.end() ? 0 : tagIt->second;
  }

  void FailGetLatestForConn(uint32_t connId) {
    std::lock_guard<std::mutex> lock(mu_);
    failGetLatestConnIds_.emplace(connId);
  }

  void RejectCommandForTag(std::string tag, std::string reason = "强制命令拒绝") {
    std::lock_guard<std::mutex> lock(mu_);
    rejectCommandReasonsByTag_[std::move(tag)] = std::move(reason);
  }

  bool HasConnection(const std::string& module, const std::string& conn) const {
    std::lock_guard<std::mutex> lock(mu_);
    return conns_.contains(ConnKey{module, conn});
  }

  size_t GetPublishCount(uint32_t connId, const std::string& tag) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto connIt = publishCountByConnId_.find(connId);
    if (connIt == publishCountByConnId_.end()) {
      return 0;
    }
    auto tagIt = connIt->second.find(tag);
    if (tagIt == connIt->second.end()) {
      return 0;
    }
    return tagIt->second;
  }

  std::vector<DataCenterProto::PointUpdate> GetPublishedUpdates(uint32_t connId,
                                                                const std::string& tag) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto connIt = publishHistoryByConnId_.find(connId);
    if (connIt == publishHistoryByConnId_.end()) {
      return {};
    }
    auto tagIt = connIt->second.find(tag);
    if (tagIt == connIt->second.end()) {
      return {};
    }
    return tagIt->second;
  }

  bool WaitForPublishCount(uint32_t connId, const std::string& tag,
                           size_t expected,
                           std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(mu_);
    return publishCv_.wait_for(lock, timeout, [&]() {
      const auto connIt = publishCountByConnId_.find(connId);
      if (connIt == publishCountByConnId_.end()) {
        return false;
      }
      const auto tagIt = connIt->second.find(tag);
      return tagIt != connIt->second.end() && tagIt->second >= expected;
    });
  }

  size_t GetCommandCount(uint32_t connId, const std::string& tag) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto connIt = commandCountByConnId_.find(connId);
    if (connIt == commandCountByConnId_.end()) {
      return 0;
    }
    auto tagIt = connIt->second.find(tag);
    if (tagIt == connIt->second.end()) {
      return 0;
    }
    return tagIt->second;
  }

  size_t GetSubscriptionCount(uint32_t connId) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = subscriptionsByConnId_.find(connId);
    if (it == subscriptionsByConnId_.end()) {
      return 0;
    }
    size_t active = 0;
    for (const auto& weak : it->second) {
      const auto subscription = weak.lock();
      if (subscription == nullptr) {
        continue;
      }
      std::lock_guard<std::mutex> subscriptionLock(subscription->mu);
      if (!subscription->closed) {
        ++active;
      }
    }
    return active;
  }

  size_t GetSubscriptionCreateCount(uint32_t connId) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = subscriptionCreateCountByConnId_.find(connId);
    return it == subscriptionCreateCountByConnId_.end() ? 0 : it->second;
  }

  grpc::Status ListConnections(DataCenterProto::ListConnectionsResponse* response) const {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response is null");
    }
    std::lock_guard<std::mutex> lock(mu_);
    response->Clear();
    for (const auto& [_, info] : conns_) {
      *response->add_conns() = info;
    }
    return grpc::Status::OK;
  }

  grpc::Status GetOrCreateConnection(
      const DataCenterProto::GetOrCreateConnectionRequest& request, DataCenterProto::ConnectionInfo* response) {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response is null");
    }
    if (!request.has_key() || request.key().module_name().empty() || request.key().conn_name().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "key.module_name/conn_name is required");
    }

    std::lock_guard<std::mutex> lock(mu_);
    ConnKey key{request.key().module_name(), request.key().conn_name()};
    auto it = conns_.find(key);
    if (it != conns_.end()) {
      response->CopyFrom(it->second);
      return grpc::Status::OK;
    }

    auto connId = nextConnId_++;
    DataCenterProto::ConnectionInfo info;
    info.set_conn_id(connId);
    info.set_module_name(key.module);
    info.set_conn_name(key.conn);
    conns_[key] = info;
    response->CopyFrom(info);
    return grpc::Status::OK;
  }

  grpc::Status RenameConnection(const DataCenterProto::RenameConnectionRequest& request,
                                DataCenterProto::ConnectionInfo* response) {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
    }
    if (!request.has_old_key() || request.old_key().module_name().empty() || request.old_key().conn_name().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "old_key.module_name/conn_name 不能为空");
    }
    if (!request.has_new_key() || request.new_key().module_name().empty() || request.new_key().conn_name().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "new_key.module_name/conn_name 不能为空");
    }

    std::lock_guard<std::mutex> lock(mu_);
    ConnKey oldKey{request.old_key().module_name(), request.old_key().conn_name()};
    auto it = conns_.find(oldKey);
    if (it == conns_.end()) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "连接不存在");
    }

    ConnKey newKey{request.new_key().module_name(), request.new_key().conn_name()};
    if (oldKey == newKey) {
      response->CopyFrom(it->second);
      return grpc::Status::OK;
    }

    auto newIt = conns_.find(newKey);
    if (newIt != conns_.end() && newIt->second.conn_id() != it->second.conn_id()) {
      return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "连接已存在");
    }

    auto info = it->second;
    conns_.erase(it);
    info.set_module_name(newKey.module);
    info.set_conn_name(newKey.conn);
    conns_[newKey] = info;
    response->CopyFrom(info);
    return grpc::Status::OK;
  }

  grpc::Status DeleteConnection(const DataCenterProto::DeleteConnectionRequest& request) {
    if (!request.has_key() || request.key().module_name().empty() || request.key().conn_name().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "key.module_name/conn_name is required");
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (failDeleteConnNames_.contains(request.key().conn_name())) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "forced delete failure");
    }

    ConnKey key{request.key().module_name(), request.key().conn_name()};
    auto it = conns_.find(key);
    if (it == conns_.end()) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "connection not found");
    }
    closeSubscriptionsLocked(it->second.conn_id());
    conns_.erase(it);
    return grpc::Status::OK;
  }

  grpc::Status UpsertRoutes(const DataCenterProto::UpsertRoutesRequest& request) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::unordered_map<uint32_t, ConnKey> keysByConnId;
    for (const auto& [key, conn] : conns_) {
      keysByConnId.emplace(conn.conn_id(), key);
    }
    const auto resolveEndpoint = [&](const DataCenterProto::Endpoint& endpoint,
                                     const char* direction) -> grpc::Status {
      if (endpoint.tag().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tag 不能为空");
      }
      if (endpoint.module_name().empty() != endpoint.conn_name().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::string(direction) + " 稳定连接主键不完整");
      }
      const bool hasStableKey = !endpoint.module_name().empty() && !endpoint.conn_name().empty();
      if (!hasStableKey) {
        if (endpoint.conn_id() == 0) {
          return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
        }
        if (!keysByConnId.contains(endpoint.conn_id())) {
          return grpc::Status(grpc::StatusCode::NOT_FOUND, std::string(direction) + " conn_id 未找到");
        }
        return grpc::Status::OK;
      }

      ConnKey stableKey{endpoint.module_name(), endpoint.conn_name()};
      if (!conns_.contains(stableKey)) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, std::string(direction) + " 稳定连接主键未找到");
      }
      return grpc::Status::OK;
    };
    for (const auto& route : request.routes()) {
      if (!route.has_src() || !route.has_dst()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "route src/dst is required");
      }
      auto status = resolveEndpoint(route.src(), "src");
      if (!status.ok()) {
        return status;
      }
      status = resolveEndpoint(route.dst(), "dst");
      if (!status.ok()) {
        return status;
      }
    }
    return grpc::Status::OK;
  }

  grpc::Status Publish(const DataCenterProto::PublishRequest& request) {
    if (request.conn_id() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
    }
    if (request.tag().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tag 不能为空");
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (failPublishTags_.contains(request.tag())) {
        failedPublishCountByConnId_[request.conn_id()][request.tag()] += 1;
        return grpc::Status(grpc::StatusCode::INTERNAL, "强制发布失败");
      }
    }

    DataCenterProto::PointUpdate update;
    update.set_src_conn_id(request.conn_id());
    update.set_dst_conn_id(request.conn_id());
    update.set_src_tag(request.tag());
    update.set_dst_tag(request.tag());
    update.mutable_value()->CopyFrom(request.value());
    // 测试保留发布方的原始关联，便于逐笔核对。目标路由由用例通过 DeliverUpdate 注入。
    if (request.has_agc_dispatch()) *update.mutable_agc_dispatch() = request.agc_dispatch();
    if (request.has_agc_feedback()) *update.mutable_agc_feedback() = request.agc_feedback();
    update.set_ts_ms(request.ts_ms());
    auto quality = request.quality();
    if (request.has_quality_flags()) {
      const auto flags = request.quality_flags();
      // 补齐省略的摘要，也允许测试注入显式不一致的上游数据。
      if (quality == DataCenterProto::QUALITY_UNSPECIFIED) {
        quality = (flags & DataCenterProto::QUALITY_FLAG_INVALID) != 0
                      ? DataCenterProto::QUALITY_BAD
                  : flags == 0 ? DataCenterProto::QUALITY_GOOD
                               : DataCenterProto::QUALITY_UNCERTAIN;
      }
      update.set_quality_flags(flags);
    }
    update.set_quality(quality);

    std::vector<std::shared_ptr<SubscriptionState>> subscriptions;
    {
      std::lock_guard<std::mutex> lock(mu_);
      latestByConnId_[request.conn_id()][request.tag()] = update;
      publishCountByConnId_[request.conn_id()][request.tag()] += 1;
      publishHistoryByConnId_[request.conn_id()][request.tag()].push_back(update);
      auto& watchers = subscriptionsByConnId_[request.conn_id()];
      for (auto it = watchers.begin(); it != watchers.end();) {
        if (auto sub = it->lock()) {
          subscriptions.push_back(std::move(sub));
          ++it;
        } else {
          it = watchers.erase(it);
        }
      }
    }
    for (const auto& sub : subscriptions) {
      if (!sub->Matches(request.tag())) {
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(sub->mu);
        if (sub->closed) {
          continue;
        }
        sub->queue.push_back(update);
      }
      sub->cv.notify_one();
    }
    publishCv_.notify_all();
    return grpc::Status::OK;
  }

  grpc::Status BatchPublish(
      const DataCenterProto::BatchPublishRequest& request) {
    for (const auto& point : request.points()) {
      const auto status = Publish(point);
      if (!status.ok()) {
        return status;
      }
    }
    return grpc::Status::OK;
  }

  void DeliverUpdate(const DataCenterProto::PointUpdate& update) {
    std::vector<std::shared_ptr<SubscriptionState>> subscriptions;
    {
      std::lock_guard<std::mutex> lock(mu_);
      latestByConnId_[update.dst_conn_id()][update.dst_tag()] = update;
      auto watchersIt = subscriptionsByConnId_.find(update.dst_conn_id());
      if (watchersIt == subscriptionsByConnId_.end()) {
        return;
      }
      auto& watchers = watchersIt->second;
      for (auto it = watchers.begin(); it != watchers.end();) {
        if (auto sub = it->lock()) {
          subscriptions.push_back(std::move(sub));
          ++it;
        } else {
          it = watchers.erase(it);
        }
      }
    }
    for (const auto& sub : subscriptions) {
      if (!sub->Matches(update.dst_tag())) {
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(sub->mu);
        if (sub->closed) {
          continue;
        }
        sub->queue.push_back(update);
      }
      sub->cv.notify_one();
    }
  }

  grpc::Status ExecuteCommand(const DataCenterProto::ExecuteCommandRequest& request,
                              DataCenterProto::ExecuteCommandResponse* response) {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response 为空");
    }
    response->Clear();
    if (!request.has_src() || request.src().conn_id() == 0 || request.src().tag().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "src 不能为空");
    }
    if (request.value().kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
    }

    std::string rejectReason;
    {
      std::lock_guard<std::mutex> lock(mu_);
      commandCountByConnId_[request.src().conn_id()][request.src().tag()] += 1;
      auto rejectIt = rejectCommandReasonsByTag_.find(request.src().tag());
      if (rejectIt != rejectCommandReasonsByTag_.end()) {
        rejectReason = rejectIt->second;
      }
    }

    if (request.has_dst()) {
      response->mutable_dst()->CopyFrom(request.dst());
    }
    switch (request.value().kind_case()) {
    case DataCenterProto::PointValue::kDecimalValue:
      response->set_requested_value_decimal(request.value().decimal_value());
      response->set_accepted_value_decimal(request.value().decimal_value());
      break;
    case DataCenterProto::PointValue::kDoubleValue:
      response->set_requested_value(request.value().double_value());
      response->set_accepted_value(request.value().double_value());
      break;
    case DataCenterProto::PointValue::kIntValue:
      response->set_requested_value(static_cast<double>(request.value().int_value()));
      response->set_accepted_value(static_cast<double>(request.value().int_value()));
      break;
    case DataCenterProto::PointValue::kBoolValue:
      response->set_requested_value(request.value().bool_value() ? 1.0 : 0.0);
      response->set_accepted_value(request.value().bool_value() ? 1.0 : 0.0);
      break;
    default:
      break;
    }
    if (!rejectReason.empty()) {
      response->set_status(DataCenterProto::COMMAND_REJECTED);
      response->set_reject_code(DataCenterProto::COMMAND_REJECT_BAD_CONFIG);
      response->set_reason(rejectReason);
      return grpc::Status::OK;
    }
    response->set_status(DataCenterProto::COMMAND_ACCEPTED);
    response->set_reject_code(DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
    response->set_reason("测试同步命令已接受");
    return grpc::Status::OK;
  }

  grpc::Status GetLatest(const DataCenterProto::GetLatestRequest& request,
                         DataCenterProto::GetLatestResponse* response) const {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response 为空");
    }
    if (request.conn_id() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (failGetLatestConnIds_.contains(request.conn_id())) {
        return grpc::Status(grpc::StatusCode::INTERNAL, "强制获取最新值失败");
      }
    }
    response->Clear();
    std::lock_guard<std::mutex> lock(mu_);
    auto it = latestByConnId_.find(request.conn_id());
    if (it == latestByConnId_.end()) {
      return grpc::Status::OK;
    }
    if (request.tags().empty()) {
      for (const auto& [_, update] : it->second) {
        *response->add_updates() = update;
      }
      return grpc::Status::OK;
    }
    for (const auto& tag : request.tags()) {
      auto tagIt = it->second.find(tag);
      if (tagIt != it->second.end()) {
        *response->add_updates() = tagIt->second;
      }
    }
    return grpc::Status::OK;
  }

  grpc::Status GetSourceLatest(const DataCenterProto::GetSourceLatestRequest& request,
                               DataCenterProto::GetSourceLatestResponse* response) const {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "response 为空");
    }
    if (request.conn_id() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
    }
    response->Clear();
    std::lock_guard<std::mutex> lock(mu_);
    auto it = latestByConnId_.find(request.conn_id());
    if (it == latestByConnId_.end()) {
      return grpc::Status::OK;
    }
    const auto append = [&](const DataCenterProto::PointUpdate& update) {
      auto* output = response->add_updates();
      output->set_conn_id(request.conn_id());
      output->set_tag(update.src_tag());
      output->mutable_value()->CopyFrom(update.value());
      output->set_ts_ms(update.ts_ms());
      output->set_quality(update.quality());
      if (update.has_quality_flags()) output->set_quality_flags(update.quality_flags());
      output->set_sequence(1);
    };
    if (request.tags().empty()) {
      for (const auto& [_, update] : it->second) append(update);
      return grpc::Status::OK;
    }
    for (const auto& tag : request.tags()) {
      auto tagIt = it->second.find(tag);
      if (tagIt != it->second.end()) append(tagIt->second);
    }
    return grpc::Status::OK;
  }

  std::unique_ptr<grpc::ClientReaderInterface<DataCenterProto::PointUpdate>> Subscribe(
      const DataCenterProto::SubscribeRequest& request, grpc::ClientContext* context = nullptr) const {
    if (request.conn_id() == 0) {
      return nullptr;
    }
    auto subscription = std::make_shared<SubscriptionState>(
        request.conn_id(),
        std::vector<std::string>(request.tags().begin(), request.tags().end()));
    if (request.snapshot()) {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_) {
        return nullptr;
      }
      auto it = latestByConnId_.find(request.conn_id());
      if (it != latestByConnId_.end()) {
        if (request.tags().empty()) {
          for (const auto& [_, update] : it->second) {
            subscription->queue.push_back(update);
          }
        } else {
          for (const auto& tag : request.tags()) {
            auto tagIt = it->second.find(tag);
            if (tagIt != it->second.end()) {
              subscription->queue.push_back(tagIt->second);
            }
          }
        }
      }
      // 快照只用于恢复已知量测，不能成为新一轮写后实测。
      for (auto& update : subscription->queue) update.clear_agc_feedback();
      // 对齐真实 DataCenter GetLatest 的目标标签词典序，快照顺序不依赖请求或哈希表顺序。
      std::sort(subscription->queue.begin(), subscription->queue.end(),
                [](const auto& lhs, const auto& rhs) { return lhs.dst_tag() < rhs.dst_tag(); });
      subscriptionsByConnId_[request.conn_id()].push_back(subscription);
      ++subscriptionCreateCountByConnId_[request.conn_id()];
    }
    if (!request.snapshot()) {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_) {
        return nullptr;
      }
      subscriptionsByConnId_[request.conn_id()].push_back(subscription);
      ++subscriptionCreateCountByConnId_[request.conn_id()];
    }
    return std::make_unique<FakePointUpdateReader>(std::move(subscription), context, request);
  }

private:
  void closeSubscriptionsLocked(uint32_t connId) {
    const auto it = subscriptionsByConnId_.find(connId);
    if (it == subscriptionsByConnId_.end()) {
      return;
    }
    for (const auto& weak : it->second) {
      if (auto subscription = weak.lock()) {
        subscription->Close();
      }
    }
    subscriptionsByConnId_.erase(it);
  }

  mutable std::mutex mu_;
  mutable std::condition_variable publishCv_;
  uint32_t nextConnId_ = 1;
  bool closed_{false};
  std::unordered_map<ConnKey, DataCenterProto::ConnectionInfo, ConnKeyHash> conns_;
  std::unordered_set<std::string> failDeleteConnNames_;
  std::unordered_set<std::string> failPublishTags_;
  std::unordered_set<uint32_t> failGetLatestConnIds_;
  std::unordered_map<std::string, std::string> rejectCommandReasonsByTag_;
  std::unordered_map<uint32_t, std::unordered_map<std::string, DataCenterProto::PointUpdate>> latestByConnId_;
  std::unordered_map<uint32_t, std::unordered_map<std::string, size_t>> publishCountByConnId_;
  std::unordered_map<uint32_t, std::unordered_map<std::string, size_t>> failedPublishCountByConnId_;
  std::unordered_map<uint32_t, std::unordered_map<std::string, std::vector<DataCenterProto::PointUpdate>>>
      publishHistoryByConnId_;
  std::unordered_map<uint32_t, std::unordered_map<std::string, size_t>> commandCountByConnId_;
  mutable std::unordered_map<uint32_t, size_t> subscriptionCreateCountByConnId_;
  mutable std::unordered_map<uint32_t, std::vector<std::weak_ptr<SubscriptionState>>> subscriptionsByConnId_;
};

inline std::shared_ptr<DataCenterProto::MockDataCenterServiceStub> MakeStub(FakeDataCenterState* state) {
  auto stub = std::make_shared<DataCenterProto::MockDataCenterServiceStub>();

  ON_CALL(*stub, ListConnections(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::Empty&, DataCenterProto::ListConnectionsResponse* resp) {
        return state->ListConnections(resp);
      }));

  ON_CALL(*stub, GetOrCreateConnection(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::GetOrCreateConnectionRequest& req, DataCenterProto::ConnectionInfo* resp) {
        return state->GetOrCreateConnection(req, resp);
      }));

  ON_CALL(*stub, RenameConnection(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*,
                                               const DataCenterProto::RenameConnectionRequest& req,
                                               DataCenterProto::ConnectionInfo* resp) {
        return state->RenameConnection(req, resp);
      }));

  ON_CALL(*stub, DeleteConnection(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::DeleteConnectionRequest& req, DataCenterProto::Empty*) {
        return state->DeleteConnection(req);
      }));

  ON_CALL(*stub, UpsertConnTags(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([](grpc::ClientContext*, const DataCenterProto::UpsertConnTagsRequest& req, DataCenterProto::Empty*) {
        if (req.conn_id() == 0) {
          return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id is required");
        }
        for (const auto& tag : req.tags()) {
          if (tag.empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags contains empty string");
          }
        }
        return grpc::Status::OK;
      }));

  ON_CALL(*stub, UpsertRoutes(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::UpsertRoutesRequest& req, DataCenterProto::Empty*) {
        return state->UpsertRoutes(req);
      }));

  ON_CALL(*stub, Publish(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::PublishRequest& req, DataCenterProto::Empty*) {
        return state->Publish(req);
      }));

  ON_CALL(*stub, BatchPublish(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke(
          [state](grpc::ClientContext*,
                  const DataCenterProto::BatchPublishRequest& req,
                  DataCenterProto::Empty*) {
            return state->BatchPublish(req);
          }));

  ON_CALL(*stub, ExecuteCommand(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*,
                                               const DataCenterProto::ExecuteCommandRequest& req,
                                               DataCenterProto::ExecuteCommandResponse* resp) {
        return state->ExecuteCommand(req, resp);
      }));

  ON_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::GetLatestRequest& req, DataCenterProto::GetLatestResponse* resp) {
        return state->GetLatest(req, resp);
      }));

  ON_CALL(*stub, GetSourceLatest(::testing::_, ::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext*, const DataCenterProto::GetSourceLatestRequest& req, DataCenterProto::GetSourceLatestResponse* resp) {
        return state->GetSourceLatest(req, resp);
      }));

  ON_CALL(*stub, SubscribeRaw(::testing::_, ::testing::_))
      .WillByDefault(::testing::Invoke([state](grpc::ClientContext* context, const DataCenterProto::SubscribeRequest& req) {
        return state->Subscribe(req, context).release();
      }));

  return stub;
}
