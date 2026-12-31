#include "AgvcDataCenterClient.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <utility>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

#include "mskdsp/Decimal20.hpp"

namespace AGVC {
namespace {
constexpr const char* kDefaultDataCenterModuleName = "DataCenter";
}  // namespace

DataCenterClient::DataCenterClient(std::string moduleName) :
  moduleName_(std::move(moduleName)),
  serverAddress_(buildUnixSocketAddress(kDefaultDataCenterModuleName)) {}

void DataCenterClient::setStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub) {
  std::lock_guard<std::mutex> lock(mu_);
  stub_ = std::move(stub);
  channel_.reset();
}

void DataCenterClient::setServerAddress(std::string address) {
  std::lock_guard<std::mutex> lock(mu_);
  serverAddress_ = std::move(address);
  channel_.reset();
  stub_.reset();
}

grpc::Status DataCenterClient::ConnectionExists(const std::string& connName, bool* outExists) {
  if (outExists == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "outExists 为空");
  }
  *outExists = false;
  if (connName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }

  auto stub = getStub();
  grpc::ClientContext ctx;
  DataCenterProto::Empty req;
  DataCenterProto::ListConnectionsResponse resp;
  auto status = stub->ListConnections(&ctx, req, &resp);
  if (!status.ok()) {
    return status;
  }

  for (const auto& conn : resp.conns()) {
    if (conn.module_name() == moduleName_ && conn.conn_name() == connName) {
      *outExists = true;
      break;
    }
  }
  return grpc::Status::OK;
}

grpc::Status DataCenterClient::GetOrCreateConnection(const std::string& connName, DataCenterProto::ConnectionInfo* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (connName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }

  auto stub = getStub();
  DataCenterProto::GetOrCreateConnectionRequest req;
  auto* key = req.mutable_key();
  key->set_module_name(moduleName_);
  key->set_conn_name(connName);

  grpc::ClientContext ctx;
  out->Clear();
  return stub->GetOrCreateConnection(&ctx, req, out);
}

grpc::Status DataCenterClient::RenameConnection(
    const std::string& oldConnName, const std::string& newConnName, DataCenterProto::ConnectionInfo* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (oldConnName.empty() || newConnName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "old_conn_name/new_conn_name 不能为空");
  }

  auto stub = getStub();
  DataCenterProto::RenameConnectionRequest req;
  req.mutable_old_key()->set_module_name(moduleName_);
  req.mutable_old_key()->set_conn_name(oldConnName);
  req.mutable_new_key()->set_module_name(moduleName_);
  req.mutable_new_key()->set_conn_name(newConnName);

  grpc::ClientContext ctx;
  out->Clear();
  return stub->RenameConnection(&ctx, req, out);
}

grpc::Status DataCenterClient::DeleteConnection(const std::string& connName) {
  if (connName.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }

  auto stub = getStub();
  DataCenterProto::DeleteConnectionRequest req;
  auto* key = req.mutable_key();
  key->set_module_name(moduleName_);
  key->set_conn_name(connName);

  grpc::ClientContext ctx;
  DataCenterProto::Empty resp;
  return stub->DeleteConnection(&ctx, req, &resp);
}

grpc::Status DataCenterClient::UpsertConnTags(uint32_t connId, const std::vector<std::string>& tags, bool replace) {
  if (connId == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }
  for (const auto& tag : tags) {
    if (tag.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags 包含空字符串");
    }
  }

  auto stub = getStub();
  DataCenterProto::UpsertConnTagsRequest req;
  req.set_conn_id(connId);
  req.set_replace(replace);
  for (const auto& tag : tags) {
    req.add_tags(tag);
  }

  grpc::ClientContext ctx;
  DataCenterProto::Empty resp;
  return stub->UpsertConnTags(&ctx, req, &resp);
}

grpc::Status DataCenterClient::PublishValue(
    uint32_t connId, const std::string& tag, const DataCenterProto::PointValue& value,
    DataCenterProto::Quality quality, int64_t tsMs, const DataCenterProto::AgcPowerDispatch* dispatch) {
  if (connId == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }
  if (tag.empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tag 不能为空");
  }
  if (value.kind_case() == DataCenterProto::PointValue::KIND_NOT_SET) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "value 不能为空");
  }

  auto stub = getStub();
  DataCenterProto::PublishRequest req;
  req.set_conn_id(connId);
  req.set_tag(tag);
  if (dispatch != nullptr) *req.mutable_agc_dispatch() = *dispatch;
  req.mutable_value()->CopyFrom(value);
  if (tsMs > 0) {
    req.set_ts_ms(tsMs);
  }
  req.set_quality(quality);

  grpc::ClientContext ctx;
  DataCenterProto::Empty resp;
  return stub->Publish(&ctx, req, &resp);
}

grpc::Status DataCenterClient::PublishDouble(
    uint32_t connId, const std::string& tag, double value, DataCenterProto::Quality quality, int64_t tsMs) {
  DataCenterProto::PointValue pointValue;
  pointValue.set_double_value(value);
  return PublishValue(connId, tag, pointValue, quality, tsMs);
}

grpc::Status DataCenterClient::PublishDecimal(
    uint32_t connId, const std::string& tag, std::string value,
    DataCenterProto::Quality quality, int64_t tsMs, const DataCenterProto::AgcPowerDispatch* dispatch) {
  auto decimal = mskdsp::numeric::Decimal20::Parse(value);
  if (!decimal.has_value()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        std::string("decimal_value 解析失败: ") +
                            std::string(mskdsp::numeric::DecimalErrorMessage(decimal.error())));
  }
  DataCenterProto::PointValue pointValue;
  pointValue.set_decimal_value(decimal->ToFixedString());
  return PublishValue(connId, tag, pointValue, quality, tsMs, dispatch);
}

grpc::Status DataCenterClient::PublishCommandEchoes(const DataCenterProto::BatchPublishRequest& request) {
  if (request.points().empty()) return grpc::Status::OK;
  auto stub = getStub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(100));
  DataCenterProto::Empty response;
  return stub->BatchPublish(&context, request, &response);
}

grpc::Status DataCenterClient::GetLatest(
    uint32_t connId, const std::vector<std::string>& tags, DataCenterProto::GetLatestResponse* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (connId == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_id 不能为空");
  }
  for (const auto& tag : tags) {
    if (tag.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "tags 包含空字符串");
    }
  }

  auto stub = getStub();
  DataCenterProto::GetLatestRequest req;
  req.set_conn_id(connId);
  for (const auto& tag : tags) {
    req.add_tags(tag);
  }

  grpc::ClientContext ctx;
  out->Clear();
  return stub->GetLatest(&ctx, req, out);
}

std::unique_ptr<grpc::ClientReaderInterface<DataCenterProto::PointUpdate>> DataCenterClient::Subscribe(
    grpc::ClientContext* context, uint32_t connId, const std::vector<std::string>& tags, bool snapshot) {
  if (context == nullptr) {
    return nullptr;
  }
  if (connId == 0) {
    return nullptr;
  }
  for (const auto& tag : tags) {
    if (tag.empty()) {
      return nullptr;
    }
  }

  auto stub = getStub();
  DataCenterProto::SubscribeRequest req;
  req.set_conn_id(connId);
  req.set_snapshot(snapshot);
  for (const auto& tag : tags) {
    req.add_tags(tag);
  }

  return stub->Subscribe(context, req);
}

std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> DataCenterClient::getStub() {
  std::lock_guard<std::mutex> lock(mu_);
  ensureStubLocked();
  return stub_;
}

void DataCenterClient::ensureStubLocked() {
  if (stub_) {
    return;
  }
  if (serverAddress_.empty()) {
    serverAddress_ = buildUnixSocketAddress(kDefaultDataCenterModuleName);
  }
  channel_ = grpc::CreateChannel(serverAddress_, grpc::InsecureChannelCredentials());
  auto concrete = DataCenterProto::DataCenterService::NewStub(channel_);
  stub_ = std::shared_ptr<DataCenterProto::DataCenterService::StubInterface>(concrete.release());
}

std::string DataCenterClient::buildUnixSocketAddress(const std::string& moduleName) {
  std::error_code ec;
  auto dir = std::filesystem::path("./socket");
  if (!std::filesystem::exists(dir, ec)) {
    std::filesystem::create_directories(dir, ec);
  }

  auto absDir = std::filesystem::canonical(dir, ec);
  if (ec) {
    absDir = std::filesystem::absolute(dir, ec);
  }
  auto sockPath = absDir / (moduleName + ".sock");
  return std::format("unix:{}", sockPath.string());
}

}  // namespace AGVC
