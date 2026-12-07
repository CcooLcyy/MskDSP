#pragma once

#include "CellularDialer.grpc.pb.h"

namespace CellularDialer {

class CellularDialer;

class CellularDialerGrpcServiceImpl final : public CellularDialerProto::CellularDialerService::Service {
public:
  explicit CellularDialerGrpcServiceImpl(CellularDialer& module);

  grpc::Status GetConfig(grpc::ServerContext*, const CellularDialerProto::Empty*,
                         CellularDialerProto::DialerConfig* response) override;
  grpc::Status SetConfig(grpc::ServerContext*, const CellularDialerProto::SetConfigRequest* request,
                         CellularDialerProto::DialerConfig* response) override;
  grpc::Status GetStatus(grpc::ServerContext*, const CellularDialerProto::Empty*,
                         CellularDialerProto::DialerStatus* response) override;

private:
  CellularDialer& module_;
};

}  // namespace CellularDialer
