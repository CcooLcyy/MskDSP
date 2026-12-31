#pragma once

#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>
#include <grpcpp/support/sync_stream.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "DataCenter.grpc.pb.h"
#include "DataCenter.pb.h"

namespace AGVC {

class DataCenterClient {
public:
  explicit DataCenterClient(std::string moduleName);

  void setStub(std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub);
  void setServerAddress(std::string address);

  grpc::Status ConnectionExists(const std::string& connName, bool* outExists);
  grpc::Status GetOrCreateConnection(const std::string& connName, DataCenterProto::ConnectionInfo* out);
  grpc::Status RenameConnection(const std::string& oldConnName, const std::string& newConnName, DataCenterProto::ConnectionInfo* out);
  grpc::Status DeleteConnection(const std::string& connName);
  grpc::Status UpsertConnTags(uint32_t connId, const std::vector<std::string>& tags, bool replace);

  grpc::Status PublishValue(
      uint32_t connId,
      const std::string& tag,
      const DataCenterProto::PointValue& value,
      DataCenterProto::Quality quality,
      int64_t tsMs,
      const DataCenterProto::AgcPowerDispatch* dispatch = nullptr);
  grpc::Status PublishDouble(uint32_t connId, const std::string& tag, double value, DataCenterProto::Quality quality, int64_t tsMs);
  grpc::Status PublishDecimal(uint32_t connId, const std::string& tag, std::string value,
                              DataCenterProto::Quality quality, int64_t tsMs,
                              const DataCenterProto::AgcPowerDispatch* dispatch = nullptr);
  // 成员回显独立批量上送，限制占用控制线程的时长。
  grpc::Status PublishCommandEchoes(const DataCenterProto::BatchPublishRequest& request);

  grpc::Status GetLatest(uint32_t connId, const std::vector<std::string>& tags, DataCenterProto::GetLatestResponse* out);
  std::unique_ptr<grpc::ClientReaderInterface<DataCenterProto::PointUpdate>> Subscribe(
      grpc::ClientContext* context, uint32_t connId, const std::vector<std::string>& tags, bool snapshot);

private:
  std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> getStub();
  void ensureStubLocked();
  static std::string buildUnixSocketAddress(const std::string& moduleName);

  std::string moduleName_;
  std::string serverAddress_;
  mutable std::mutex mu_;
  std::shared_ptr<grpc::Channel> channel_;
  std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub_;
};

}  // namespace AGVC
