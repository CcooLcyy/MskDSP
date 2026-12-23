#include <gtest/gtest.h>

#include <chrono>
#include <stop_token>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "DataCenter.grpc.pb.h"
#include "ModbusRTU.h"
#include "ModbusRTUGrpcService.h"

// 验证：空表游标不变时仍传递恢复状态，没有持久化配置时也能退出恢复提示。
TEST(ModbusRtuCommandServiceTest, RestoreProgressIsIndependentOfEmptyListCursor) {
  ModbusRTU::ModbusRTU module;
  ModbusRTU::ModbusRTUGrpcServiceImpl service;
  service.setModbusRTU(&module);
  module.linkManager().PrepareLinkRestore();
  ModbusRTUProto::ListLinkChangesRequest request;
  ModbusRTUProto::ListLinkChangesResponse response;
  ASSERT_TRUE(service.ListLinkChanges(nullptr, &request, &response).ok());
  ASSERT_TRUE(response.full());
  ASSERT_TRUE(response.has_restore_progress());
  EXPECT_EQ(response.restore_progress().total(), 0u);
  ASSERT_FALSE(response.cursor().empty());
  request.set_cursor(response.cursor());
  ASSERT_TRUE(service.ListLinkChanges(nullptr, &request, &response).ok());
  EXPECT_FALSE(response.full());
  EXPECT_TRUE(response.has_restore_progress());
  EXPECT_EQ(response.cursor(), request.cursor());

  module.linkManager().LoadPersistedConfig();
  ASSERT_TRUE(service.ListLinkChanges(nullptr, &request, &response).ok());
  EXPECT_FALSE(response.has_restore_progress());
  EXPECT_EQ(response.links_size(), 0);
  EXPECT_EQ(response.cursor(), request.cursor());
}

// 验证：ModbusRTU 模块启动时会注册 CommandExecutor，调用不再返回 UNIMPLEMENTED。
TEST(ModbusRtuCommandServiceTest, ModuleRegistersCommandExecutorService) {
  ModbusRTU::ModbusRTU module;
  std::stop_source stopSource;
  std::jthread moduleThread([&]() { module.start(stopSource.get_token()); });

  const auto channel = grpc::CreateChannel(module.metaData().innerGRPCServer, grpc::InsecureChannelCredentials());
  const bool connected = channel->WaitForConnected(std::chrono::system_clock::now() + std::chrono::seconds(3));

  grpc::Status status;
  if (connected) {
    auto stub = DataCenterProto::CommandExecutor::NewStub(channel);
    grpc::ClientContext context;
    DataCenterProto::ExecuteCommandRequest request;
    DataCenterProto::ExecuteCommandResponse response;
    status = stub->ExecuteCommand(&context, request, &response);
  }

  stopSource.request_stop();
  moduleThread.join();

  ASSERT_TRUE(connected);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}
