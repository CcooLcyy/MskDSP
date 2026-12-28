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
  IEC104Proto::SetCommunicationModeRequest modeReq;
  EXPECT_EQ(service.SetCommunicationMode(&ctx, &modeReq, &linkResp).error_code(), grpc::StatusCode::FAILED_PRECONDITION);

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
  EXPECT_EQ(service.SubscribeAllFrames(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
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
  EXPECT_EQ(service.SetCommunicationMode(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  IEC104Proto::UpsertLinkRequest linkReq;
  st = service.UpsertLink(&ctx, &linkReq, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  st = service.RenameLink(&ctx, nullptr, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  st = service.QuerySoe(&ctx, nullptr, nullptr);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(service.SubscribeFrames(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(service.SubscribeAllFrames(&ctx, nullptr, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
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
  EXPECT_TRUE(listResp.supports_online_mode_switch());

  IEC104Proto::SetCommunicationModeRequest mode;
  mode.set_conn_name("missing");
  mode.set_conn_id(1);
  mode.set_mode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  mode.set_expected_configured_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_EQ(service.SetCommunicationMode(&ctx, &mode, &linkResp).error_code(), grpc::StatusCode::NOT_FOUND);

  IEC104Proto::QuerySoeRequest soeReq;
  soeReq.set_conn_name("missing");
  IEC104Proto::QuerySoeResponse soeResp;
  st = service.QuerySoe(&ctx, &soeReq, &soeResp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证全量流覆盖后续新增连接，续传后的空闲心跳不占序号、不进入单连接流。
TEST(IEC104GrpcServiceTest, AllFramesIncludesFutureLinksAndResumesFromStoredCursor) {
  FakeDataCenterState state;
  IEC104Module module;
  module.linkManager().setDataCenterStub(MakeStub(&state));
  IEC104Service service;
  service.getIEC104(&module);
  grpc::ServerBuilder builder;
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  ASSERT_TRUE(server);
  auto stub = IEC104Proto::IEC104Service::NewStub(server->InProcessChannel(grpc::ChannelArguments{}));
  grpc::ClientContext first;
  first.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  IEC104Proto::SubscribeAllFramesRequest request;
  auto reader = stub->SubscribeAllFrames(&first, request);
  IEC104Proto::FrameEvent ready;
  ASSERT_TRUE(reader->Read(&ready));
  EXPECT_EQ(ready.kind(), IEC104Proto::FRAME_EVENT_KIND_READY);
  ASSERT_FALSE(ready.capture_id().empty());
  EXPECT_TRUE(ready.conn_name().empty());
  EXPECT_EQ(ready.conn_id(), 0u);
  grpc::ClientContext future;
  future.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  IEC104Proto::SubscribeAllFramesRequest badCursor;
  badCursor.set_capture_id(ready.capture_id());
  badCursor.set_after_sequence(ready.sequence() + 1);
  auto rejected = stub->SubscribeAllFrames(&future, badCursor);
  IEC104Proto::FrameEvent ignored;
  EXPECT_FALSE(rejected->Read(&ignored));
  EXPECT_EQ(rejected->Finish().error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  std::array<uint32_t, 2> ids{};
  for (size_t i = 0; i < ids.size(); ++i) {
    IEC104Proto::UpsertLinkRequest upsert;
    auto* config = upsert.mutable_config();
    config->set_conn_name("new-link-" + std::to_string(i));
    config->set_role(IEC104Proto::ROLE_CLIENT);
    config->set_ca(1);
    config->mutable_remote()->set_ip("127.0.0.1");
    config->mutable_remote()->set_port(2404);
    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(module.linkManager().UpsertLink(upsert, &info).ok());
    ids[i] = info.conn_id();
    std::shared_ptr<IEC104::FrameCapture> capture;
    ASSERT_TRUE(module.linkManager().GetFrameCapture(config->conn_name(), capture).ok());
    ASSERT_TRUE(capture->HasSubscribers());
    capture->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 2>{0x68, static_cast<uint8_t>(i)});
    IEC104Proto::FrameEvent event;
    ASSERT_TRUE(reader->Read(&event));
    EXPECT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_RX);
    EXPECT_EQ(event.sequence(), ready.sequence() + i + 1);
    EXPECT_EQ(event.conn_id(), ids[i]);
    EXPECT_EQ(event.conn_name(), config->conn_name());
    EXPECT_EQ(event.apdu(), (std::string{char(0x68), static_cast<char>(i)}));
  }
  EXPECT_NE(ids[0], ids[1]);
  first.TryCancel();
  EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::CANCELLED);

  grpc::ClientContext legacyContext;
  legacyContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(8));
  IEC104Proto::SubscribeFramesRequest legacyRequest;
  legacyRequest.set_conn_name("new-link-1");
  auto legacy = stub->SubscribeFrames(&legacyContext, legacyRequest);
  IEC104Proto::FrameEvent event;
  ASSERT_TRUE(legacy->Read(&event));
  ASSERT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_READY);

  grpc::ClientContext second;
  second.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(8));
  request.set_capture_id(ready.capture_id());
  request.set_after_sequence(ready.sequence() + 1);
  auto resumed = stub->SubscribeAllFrames(&second, request);
  ASSERT_TRUE(resumed->Read(&event));
  EXPECT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_READY);
  EXPECT_EQ(event.capture_id(), ready.capture_id());
  EXPECT_EQ(event.sequence(), request.after_sequence());
  ASSERT_TRUE(resumed->Read(&event));
  EXPECT_EQ(event.sequence(), ready.sequence() + 2);
  EXPECT_EQ(event.conn_id(), ids[1]);
  ASSERT_TRUE(resumed->Read(&event));
  ASSERT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_HEARTBEAT);
  EXPECT_GT(event.timestamp_ms(), 0);
  EXPECT_EQ(event.sequence(), 0u);
  EXPECT_EQ(event.conn_id(), 0u);
  EXPECT_TRUE(event.conn_name().empty());
  EXPECT_TRUE(event.apdu().empty());
  std::shared_ptr<IEC104::FrameCapture> capture;
  ASSERT_TRUE(module.linkManager().GetFrameCapture(legacyRequest.conn_name(), capture).ok());
  capture->Publish(IEC104Proto::FRAME_EVENT_KIND_TX, std::array<uint8_t, 2>{0x68, 0x02});
  ASSERT_TRUE(resumed->Read(&event));
  EXPECT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_TX);
  EXPECT_EQ(event.sequence(), ready.sequence() + 3);
  ASSERT_TRUE(legacy->Read(&event));
  EXPECT_EQ(event.kind(), IEC104Proto::FRAME_EVENT_KIND_TX);
  service.StopFrameSubscriptions();
  EXPECT_FALSE(legacy->Read(&event));
  EXPECT_EQ(legacy->Finish().error_code(), grpc::StatusCode::CANCELLED);
  EXPECT_FALSE(resumed->Read(&event));
  EXPECT_EQ(resumed->Finish().error_code(), grpc::StatusCode::CANCELLED);
}

// 验证已配置的停止态连接可建立订阅，新旧接口共享服务上限并可停止所有订阅。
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
  grpc::ClientContext allContext;
  allContext.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  auto all = stub->SubscribeAllFrames(&allContext, IEC104Proto::SubscribeAllFramesRequest{});
  EXPECT_FALSE(all->Read(&event));
  EXPECT_EQ(all->Finish().error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);

  service.StopFrameSubscriptions();
  for (const auto& reader : readers) {
    EXPECT_FALSE(reader->Read(&event));
    EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::CANCELLED);
  }
}
