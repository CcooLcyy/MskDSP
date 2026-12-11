#include <gtest/gtest.h>
#include <grpcpp/client_context.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/support/channel_arguments.h>
#include <grpcpp/support/sync_stream.h>

#include <array>
#include <chrono>
#include <memory>

#include "IEC104GrpcService.h"
#include "IEC104.h"
#include "support/FakeDataCenter.hpp"

namespace {
using IEC104Module = IEC104::IEC104;
using IEC104Service = IEC104::IEC104GrpcServiceImpl;
}  // 命名空间结束

// 验证：IEC104 服务未就绪时返回 FAILED_PRECONDITION。
TEST(IEC104GrpcServiceTest, RejectsWhenModuleNotReady) {
  IEC104Service service;
  grpc::ServerContext ctx;

  IEC104Proto::UpsertLinkRequest linkReq;
  IEC104Proto::LinkInfo linkResp;
  auto st = service.UpsertLink(&ctx, &linkReq, &linkResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::RenameLinkRequest renameReq;
  st = service.RenameLink(&ctx, &renameReq, &linkResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::GetLinkRequest getReq;
  st = service.GetLink(&ctx, &getReq, &linkResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::ListLinksResponse listResp;
  st = service.ListLinks(&ctx, nullptr, &listResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::QuerySoeRequest soeReq;
  IEC104Proto::QuerySoeResponse soeResp;
  st = service.QuerySoe(&ctx, &soeReq, &soeResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(service.SubscribeFrames(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  IEC104Proto::SimulationPeriodicReportRequest periodicReq;
  IEC104Proto::SimulationPeriodicStatus periodicResp;
  EXPECT_EQ(service.SetSimulationPeriodicReport(&ctx, &periodicReq, &periodicResp).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  IEC104Proto::SimulationRequest simulationReq;
  EXPECT_EQ(service.GetSimulationPeriodicStatus(&ctx, &simulationReq, &periodicResp).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：请求/响应为空时返回 INVALID_ARGUMENT。
TEST(IEC104GrpcServiceTest, RejectsNullRequestOrResponse) {
  IEC104Module module;
  IEC104Service service;
  service.getIEC104(&module);

  grpc::ServerContext ctx;
  auto st = service.UpsertLink(&ctx, nullptr, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  IEC104Proto::UpsertLinkRequest linkReq;
  st = service.UpsertLink(&ctx, &linkReq, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  st = service.RenameLink(&ctx, nullptr, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  st = service.QuerySoe(&ctx, nullptr, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(service.SubscribeFrames(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(service.SetSimulationPeriodicReport(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(service.GetSimulationPeriodicStatus(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：正常委托路径可执行。
TEST(IEC104GrpcServiceTest, DelegatesToLinkManager) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  IEC104Module module;
  module.linkManager().setDataCenterStub(stub);

  IEC104Service service;
  service.getIEC104(&module);

  grpc::ServerContext ctx;

  IEC104Proto::GetLinkRequest getReq;
  getReq.set_conn_name("missing");
  IEC104Proto::LinkInfo linkResp;
  auto st = service.GetLink(&ctx, &getReq, &linkResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);

  IEC104Proto::ListLinksResponse listResp;
  st = service.ListLinks(&ctx, nullptr, &listResp);
  EXPECT_TRUE(st.ok());

  IEC104Proto::QuerySoeRequest soeReq;
  soeReq.set_conn_name("missing");
  IEC104Proto::QuerySoeResponse soeResp;
  st = service.QuerySoe(&ctx, &soeReq, &soeResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证已配置的停止态连接可建立订阅，超过服务上限时拒绝新订阅并可停止所有订阅。
TEST(IEC104GrpcServiceTest, FrameSubscriptionReadyLimitAndShutdown) {
  FakeDataCenterState state;
  IEC104Module module;
  module.linkManager().setDataCenterStub(MakeStub(&state));
  IEC104Service service;
  service.getIEC104(&module);

  constexpr auto kConnName = "inactive-frame-monitor";
  IEC104Proto::UpsertLinkRequest upsert;
  auto* config = upsert.mutable_config();
  config->set_conn_name(kConnName);
  config->set_role(IEC104Proto::ROLE_SERVER);
  config->set_ca(1);
  config->mutable_local()->set_ip("127.0.0.1");
  config->mutable_local()->set_port(2404);
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(module.linkManager().UpsertLink(upsert, &info).ok());

  grpc::ServerBuilder builder;
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  ASSERT_TRUE(server);
  auto stub = IEC104Proto::IEC104Service::NewStub(server->InProcessChannel(grpc::ChannelArguments{}));

  IEC104Proto::SubscribeFramesRequest request;
  request.set_conn_name("missing-frame-monitor");
  grpc::ClientContext missingContext;
  missingContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  auto missing = stub->SubscribeFrames(&missingContext, request);
  IEC104Proto::FrameEvent event;
  EXPECT_FALSE(missing->Read(&event));
  EXPECT_EQ(missing->Finish().error_code(), grpc::StatusCode::NOT_FOUND);

  request.set_conn_name(kConnName);
  std::array<grpc::ClientContext, 4> contexts;
  std::array<std::unique_ptr<grpc::ClientReader<IEC104Proto::FrameEvent>>, 4> readers;
  for (size_t index = 0; index < readers.size(); ++index) {
    contexts[index].set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
    readers[index] = stub->SubscribeFrames(&contexts[index], request);
    ASSERT_TRUE(readers[index]->Read(&event));
    EXPECT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_READY);
    EXPECT_EQ(event.conn_name(), kConnName);
    EXPECT_GT(event.timestamp_ms(), 0);
    EXPECT_TRUE(event.apdu().empty());
  }

  grpc::ClientContext excessContext;
  excessContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  auto excess = stub->SubscribeFrames(&excessContext, request);
  EXPECT_FALSE(excess->Read(&event));
  EXPECT_EQ(excess->Finish().error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);

  service.StopFrameSubscriptions();
  for (const auto& reader : readers) {
    EXPECT_FALSE(reader->Read(&event));
    EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::CANCELLED);
  }
}
