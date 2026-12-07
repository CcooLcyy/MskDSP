#include "CellularDialerGrpcService.h"

#include "CellularDialer.h"

namespace CellularDialer {
namespace Proto = CellularDialerProto;

CellularDialerGrpcServiceImpl::CellularDialerGrpcServiceImpl(CellularDialer& module)
    : module_(module) {}

grpc::Status CellularDialerGrpcServiceImpl::GetConfig(grpc::ServerContext*, const Proto::Empty*,
                                                     Proto::DialerConfig* response) {
  *response = module_.GetConfig();
  return grpc::Status::OK;
}

grpc::Status CellularDialerGrpcServiceImpl::SetConfig(grpc::ServerContext* context,
                                                     const Proto::SetConfigRequest* request,
                                                     Proto::DialerConfig* response) {
  if (context->IsCancelled()) {
    return {grpc::StatusCode::CANCELLED, "拨号配置请求已取消"};
  }
  return module_.SetConfig(*request, response);
}

grpc::Status CellularDialerGrpcServiceImpl::GetStatus(grpc::ServerContext*, const Proto::Empty*,
                                                     Proto::DialerStatus* response) {
  *response = module_.GetStatus();
  return grpc::Status::OK;
}

}  // namespace CellularDialer
