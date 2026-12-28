#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include "DataCenter_mock.grpc.pb.h"
#include "IEC104LinkManager.h"
#include "IEC104LinkStore.h"
#include "IEC104TcpLink.h"
#include "support/FakeDataCenter.hpp"

namespace {
using IEC104::LinkManager;
using IEC104::PointValue;
using IEC104::CommandValue;

using ::testing::_;
using ::testing::InSequence;
using ::testing::Invoke;

IEC104Proto::UpsertLinkRequest MakeClientLinkReq(const char* connName) {
  IEC104Proto::UpsertLinkRequest req;
  auto* cfg = req.mutable_config();
  cfg->set_conn_name(connName);
  cfg->set_role(IEC104Proto::ROLE_CLIENT);
  cfg->mutable_remote()->set_ip("127.0.0.1");
  cfg->mutable_remote()->set_port(2404);
  cfg->set_ca(1);
  cfg->set_oa(1);
  req.set_create_only(true);
  return req;
}

uint16_t AllocateFreeTcpPort() {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  asio::io_context io;
  tcp::acceptor acceptor(io);
  acceptor.open(tcp::v4());
  acceptor.bind(tcp::endpoint(asio::ip::address_v4::loopback(), 0));
  return acceptor.local_endpoint().port();
}

IEC104Proto::UpsertLinkRequest MakeServerLinkReq(const char* connName, const char* ip, uint16_t port) {
  IEC104Proto::UpsertLinkRequest req;
  auto* cfg = req.mutable_config();
  cfg->set_conn_name(connName);
  cfg->set_role(IEC104Proto::ROLE_SERVER);
  cfg->mutable_local()->set_ip(ip);
  cfg->mutable_local()->set_port(port);
  cfg->set_ca(1);
  cfg->set_oa(1);
  req.set_create_only(true);
  return req;
}

IEC104Proto::Point MakePoint(const char* tag, uint32_t ioa) {
  IEC104Proto::Point p;
  p.set_tag(tag);
  p.set_ioa(ioa);
  p.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  return p;
}

IEC104Proto::Point MakeBoolPoint(const char* tag, uint32_t ioa) {
  IEC104Proto::Point p;
  p.set_tag(tag);
  p.set_ioa(ioa);
  p.set_type(IEC104Proto::POINT_TYPE_SINGLE);
  return p;
}

IEC104Proto::SetCommunicationModeRequest MakeModeRequest(const IEC104Proto::LinkInfo& link,
                                                       IEC104Proto::CommunicationMode mode) {
  IEC104Proto::SetCommunicationModeRequest request;
  request.set_conn_name(link.config().conn_name());
  request.set_conn_id(link.conn_id());
  request.set_mode(mode);
  request.set_expected_configured_mode(link.config().communication_mode());
  return request;
}

class ScopedTempDir {
public:
  ScopedTempDir() {
    auto base = std::filesystem::current_path();
    path_ = base / ("iec104_link_manager_test_tmp_" + std::to_string(counter_++));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const { return path_; }

private:
  inline static uint64_t counter_ = 0;
  std::filesystem::path path_;
};
}  // 命名空间结束

namespace IEC104 {
class IEC104LinkManagerTestPeer {
public:
  static grpc::Status HandleClientPointValue(LinkManager& mgr, const std::string& connName, const PointValue& pv) {
    return mgr.handleClientPointValue(connName, pv);
  }

  static CommandResult HandleCommandValue(LinkManager& mgr, const std::string& connName, const CommandValue& cv) {
    return mgr.handleCommandValue(connName, cv);
  }

  static grpc::Status HandleTimeSyncCommand(LinkManager& mgr, const std::string& connName, int64_t tsMs) {
    return mgr.handleTimeSyncCommand(connName, tsMs);
  }

  static void SetSystemTimeSetter(LinkManager& mgr, std::function<grpc::Status(int64_t)> setter) {
    mgr.systemTimeSetter_ = std::move(setter);
  }

  static void SetStartTransport(LinkManager& mgr, std::function<grpc::Status(TcpLink&, boost::system::error_code*, bool)> start) {
    mgr.startTransport_ = std::move(start);
  }

  // 仅替换配置存储，便于验证 SQLite 不可访问时不影响活动 TCP 会话。
  static void SetLinkStorePath(LinkManager& mgr, const std::filesystem::path& path) {
    std::lock_guard lock(mgr.mu_);
    mgr.linkStore_ = std::make_unique<IEC104LinkStore>(path);
  }

  static std::vector<PointValue> BuildInterrogationSnapshot(LinkManager& mgr, const std::string& connName) {
    return mgr.buildInterrogationSnapshot(connName);
  }

  // 直接推进周期计划并执行一次到期处理，避免依赖后台线程的唤醒时间。
  static grpc::Status SendDueSimulation(LinkManager& mgr, const std::string& connName) {
    std::shared_ptr<LinkManager::SinglePointReports> reports;
    {
      std::lock_guard lock(mgr.mu_);
      auto& link = mgr.linksByName_.at(connName);
      reports = link.singleReports;
      link.simulationPeriodic.Disable();
      link.simulationPeriodic.Configure(true, 1, detail::SimulationPeriodicSchedule::Clock::now() - std::chrono::seconds(2));
    }
    return mgr.sendSimulationValues(connName, reports, true);
  }
};
}  // IEC104 命名空间结束

namespace {
using IEC104::IEC104LinkManagerTestPeer;
}  // 命名空间结束

// 验证：create_only UpsertLink 会向 DataCenter 取/建 conn_id，并回填到 LinkInfo。
TEST(IEC104LinkManagerTest, UpsertLinkCreateOnlyReturnsConnId) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  auto req = MakeClientLinkReq("conn-1");

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  EXPECT_NE(info.conn_id(), 0u);
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(info.connection_state(), IEC104Proto::CONNECTION_STATE_DISCONNECTED);
  EXPECT_EQ(info.config().conn_name(), "conn-1");
  EXPECT_TRUE(info.config().has_communication_mode());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_TRUE(state.HasConnection("IEC104", "conn-1"));
}

// 验证：空设备也声明通信模式能力，未知值在建链和修改前拒绝，旧客户端更新保留原模式。
TEST(IEC104LinkManagerTest, ValidatesAndPreservesCommunicationModePerLink) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  IEC104Proto::ListLinksResponse links;
  ASSERT_TRUE(mgr.ListLinks(&links).ok());
  EXPECT_TRUE(links.supports_communication_mode());
  EXPECT_TRUE(links.supports_online_mode_switch());
  EXPECT_EQ(links.links_size(), 0);
  EXPECT_FALSE(links.has_total_links());
  ASSERT_TRUE(mgr.ListLinks(&links, true).ok());
  EXPECT_TRUE(links.supports_communication_mode());
  EXPECT_TRUE(links.supports_online_mode_switch());
  ASSERT_TRUE(links.has_total_links());
  EXPECT_EQ(links.total_links(), 0u);

  auto request = MakeClientLinkReq("mode-a");
  IEC104Proto::LinkInfo info;
  request.mutable_config()->set_communication_mode(static_cast<IEC104Proto::CommunicationMode>(2));
  EXPECT_EQ(mgr.UpsertLink(request, &info).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_FALSE(state.HasConnection("IEC104", "mode-a"));

  request.mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("mode-b"), &info).ok());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);

  request.set_create_only(false);
  request.mutable_config()->clear_communication_mode();
  request.mutable_config()->set_ca(2);
  ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
  EXPECT_EQ(info.config().ca(), 2u);
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  request.mutable_config()->set_communication_mode(static_cast<IEC104Proto::CommunicationMode>(9));
  EXPECT_EQ(mgr.UpsertLink(request, &info).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  ASSERT_TRUE(mgr.GetLink("mode-a", &info).ok());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  request.mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
  EXPECT_TRUE(info.config().has_communication_mode());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
}

// 验证：当 DataCenter 已存在相同 (module_name, conn_name) 时，create_only UpsertLink 返回 ALREADY_EXISTS。
TEST(IEC104LinkManagerTest, UpsertLinkCreateOnlyRejectsWhenDataCenterAlreadyHasKey) {
  FakeDataCenterState state;
  state.AddConnection(42, "IEC104", "dup");
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  auto req = MakeClientLinkReq("dup");

  IEC104Proto::LinkInfo info;
  auto st = mgr.UpsertLink(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：DeleteLink 会调用 DataCenter.DeleteConnection，移除本地配置并关闭报文订阅。
TEST(IEC104LinkManagerTest, DeleteLinkCallsDataCenterDeleteAndRemovesLocal) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  auto req = MakeClientLinkReq("conn-del");

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  ASSERT_TRUE(state.HasConnection("IEC104", "conn-del"));
  std::shared_ptr<IEC104::FrameCapture> capture;
  ASSERT_TRUE(mgr.GetFrameCapture("conn-del", capture).ok());
  auto subscription = capture->Subscribe();
  ASSERT_TRUE(subscription);
  capture->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 2>{0x68, 0x00});

  ASSERT_TRUE(mgr.DeleteLink("conn-del").ok());
  EXPECT_FALSE(state.HasConnection("IEC104", "conn-del"));
  EXPECT_FALSE(capture->Subscribe());
  EXPECT_FALSE(subscription->Read([] { return true; }));

  IEC104Proto::LinkInfo got;
  auto st = mgr.GetLink("conn-del", &got);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：当 DataCenter 删除失败时，DeleteLink 标记 PENDING_DELETE 且保留本地配置以便重试。
TEST(IEC104LinkManagerTest, DeleteLinkFailureMarksPendingDeleteAndKeepsLocal) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("conn-fail");
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  auto req = MakeClientLinkReq("conn-fail");

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  auto st = mgr.DeleteLink("conn-fail");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INTERNAL);

  IEC104Proto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-fail", &got).ok());
  EXPECT_EQ(got.state(), IEC104Proto::LINK_STATE_PENDING_DELETE);
  EXPECT_EQ(mgr.SetCommunicationMode(MakeModeRequest(got, IEC104Proto::COMMUNICATION_MODE_COMPATIBLE), &info).error_code(),
            grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：当 DataCenter 返回 NOT_FOUND 时，DeleteLink 视为幂等成功并移除本地配置。
TEST(IEC104LinkManagerTest, DeleteLinkTreatsDataCenterNotFoundAsSuccess) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  auto req = MakeClientLinkReq("conn-nf");

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  ASSERT_TRUE(state.HasConnection("IEC104", "conn-nf"));

  state.RemoveConnection("IEC104", "conn-nf");
  ASSERT_FALSE(state.HasConnection("IEC104", "conn-nf"));

  ASSERT_TRUE(mgr.DeleteLink("conn-nf").ok());
  IEC104Proto::LinkInfo got;
  auto st = mgr.GetLink("conn-nf", &got);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：ROLE_SERVER 配置阶段允许暂时保留重复监听端点，便于导入后逐条修改地址。
TEST(IEC104LinkManagerTest, UpsertLinkServerAllowsDuplicateListenEndpoint) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  const auto port = AllocateFreeTcpPort();
  auto req1 = MakeServerLinkReq("server-1", "127.0.0.1", port);
  IEC104Proto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(req1, &info1).ok());
  EXPECT_TRUE(state.HasConnection("IEC104", "server-1"));

  auto req2 = MakeServerLinkReq("server-2", "127.0.0.1", port);
  IEC104Proto::LinkInfo info2;
  ASSERT_TRUE(mgr.UpsertLink(req2, &info2).ok());
  EXPECT_EQ(info1.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(info2.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_TRUE(state.HasConnection("IEC104", "server-2"));

  for (const auto &connName : {"server-1", "server-2"}) {
    IEC104Proto::UpsertPointTableRequest pointReq;
    pointReq.set_conn_name(connName);
    pointReq.set_replace(true);
    *pointReq.add_points() = MakePoint(connName, 100);
    ASSERT_TRUE(mgr.UpsertPointTable(pointReq).ok());
  }

  ASSERT_TRUE(mgr.StartLink("server-1").ok());
  auto secondStart = mgr.StartLink("server-2");
  EXPECT_EQ(secondStart.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::LinkInfo first;
  IEC104Proto::LinkInfo second;
  ASSERT_TRUE(mgr.GetLink("server-1", &first).ok());
  ASSERT_TRUE(mgr.GetLink("server-2", &second).ok());
  EXPECT_EQ(first.state(), IEC104Proto::LINK_STATE_RUNNING);
  EXPECT_EQ(second.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(second.last_error(), secondStart.error_message());
  ASSERT_TRUE(mgr.StopLink("server-1").ok());
}

// 验证：ROLE_SERVER 配置阶段允许保存当前被占用的端口，实际启动时才报告绑定失败。
TEST(IEC104LinkManagerTest, UpsertLinkServerDefersOccupiedPortCheckUntilStart) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  asio::io_context io;
  tcp::acceptor external(io);
  external.open(tcp::v4());
  external.bind(tcp::endpoint(asio::ip::address_v4::loopback(), 0));
  external.listen();
  const auto port = external.local_endpoint().port();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("server-occupied", "127.0.0.1", port);
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  EXPECT_TRUE(state.HasConnection("IEC104", "server-occupied"));

  IEC104Proto::UpsertPointTableRequest pointReq;
  pointReq.set_conn_name("server-occupied");
  pointReq.set_replace(true);
  *pointReq.add_points() = MakePoint("occupied-point", 100);
  ASSERT_TRUE(mgr.UpsertPointTable(pointReq).ok());

  auto st = mgr.StartLink("server-occupied");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("server-occupied", &got).ok());
  EXPECT_EQ(got.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(got.last_error(), st.error_message());
  EXPECT_FALSE(got.last_error().empty());

  IEC104Proto::PointTable pointTable;
  ASSERT_TRUE(mgr.GetPointTable("server-occupied", &pointTable).ok());
  ASSERT_EQ(pointTable.points_size(), 1);
  EXPECT_EQ(pointTable.points(0).tag(), "occupied-point");
}

// 验证：ROLE_SERVER 使用当前机器不存在的 IP 时仍可保存配置并保留原始地址。
TEST(IEC104LinkManagerTest, UpsertLinkServerAllowsUnassignedLocalIp) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("server-unassigned-ip", "192.0.2.1", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(info.config().local().ip(), "192.0.2.1");
  EXPECT_TRUE(state.HasConnection("IEC104", "server-unassigned-ip"));
}

// 验证：删除服务端链路后，相同监听配置可重新保存。
TEST(IEC104LinkManagerTest, DeleteLinkAllowsListenEndpointReuse) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  const auto port = AllocateFreeTcpPort();
  auto req1 = MakeServerLinkReq("server-old", "127.0.0.1", port);
  IEC104Proto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(req1, &info1).ok());

  ASSERT_TRUE(mgr.DeleteLink("server-old").ok());

  auto req2 = MakeServerLinkReq("server-new", "127.0.0.1", port);
  IEC104Proto::LinkInfo info2;
  ASSERT_TRUE(mgr.UpsertLink(req2, &info2).ok());
}

// 验证：UpsertPointTable 成功后链路保持 STOPPED，需显式调用 StartLink 才启动链路功能。
TEST(IEC104LinkManagerTest, UpsertPointTableKeepsStoppedUntilExplicitStart) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-auto", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-auto");
  *ptReq.add_points() = MakePoint("A", 100);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  IEC104Proto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-auto", &got).ok());
  EXPECT_EQ(got.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_TRUE(got.last_error().empty());

  ASSERT_TRUE(mgr.StartLink("conn-auto").ok());
  ASSERT_TRUE(mgr.GetLink("conn-auto", &got).ok());
  EXPECT_EQ(got.state(), IEC104Proto::LINK_STATE_RUNNING);
  EXPECT_TRUE(got.last_error().empty());

  ASSERT_TRUE(mgr.StopLink("conn-auto").ok());
}

// 验证：运行态链路更新点表会被拒绝，调用方需先停止链路。
TEST(IEC104LinkManagerTest, UpsertPointTableRejectsWhenLinkRunning) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-running", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest pt1;
  pt1.set_conn_name("conn-running");
  *pt1.add_points() = MakePoint("A", 100);
  pt1.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pt1).ok());
  ASSERT_TRUE(mgr.StartLink("conn-running").ok());

  EXPECT_CALL(*stub, UpsertConnTags(_, _, _)).Times(0);

  IEC104Proto::UpsertPointTableRequest pt2;
  pt2.set_conn_name("conn-running");
  *pt2.add_points() = MakePoint("B", 101);
  pt2.set_replace(false);

  auto st = mgr.UpsertPointTable(pt2);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(st.error_message(), "更新点表前请先停止链路");

  IEC104Proto::PointTable out;
  ASSERT_TRUE(mgr.GetPointTable("conn-running", &out).ok());
  ASSERT_EQ(out.points_size(), 1);
  EXPECT_EQ(out.points(0).tag(), "A");

  ASSERT_TRUE(mgr.StopLink("conn-running").ok());
}

// 验证：专用接口校验连接身份、模式及配置基线，停用链路上只保存配置，不启动或影响其他连接。
TEST(IEC104LinkManagerTest, ManualModeSwitchGuardsIdentityAndKeepsStopped) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  IEC104Proto::LinkInfo link;
  IEC104Proto::LinkInfo other;
  ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("mode"), &link).ok());
  ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("other"), &other).ok());
  const auto request = MakeModeRequest(link, IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  auto invalid = request;
  invalid.clear_mode();
  EXPECT_EQ(mgr.SetCommunicationMode(invalid, &link).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  invalid.set_mode(static_cast<IEC104Proto::CommunicationMode>(7));
  EXPECT_EQ(mgr.SetCommunicationMode(invalid, &link).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  invalid = request;
  invalid.clear_expected_configured_mode();
  EXPECT_EQ(mgr.SetCommunicationMode(invalid, &link).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  invalid = request;
  invalid.set_conn_id(other.conn_id());
  EXPECT_EQ(mgr.SetCommunicationMode(invalid, &link).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  ASSERT_TRUE(mgr.SetCommunicationMode(request, &link).ok());
  EXPECT_EQ(link.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_EQ(link.state(), IEC104Proto::LINK_STATE_STOPPED);
  ASSERT_TRUE(link.has_mode_status());
  EXPECT_FALSE(link.mode_status().has_active_mode());
  EXPECT_EQ(mgr.SetCommunicationMode(request, &link).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  ASSERT_TRUE(mgr.GetLink("other", &other).ok());
  EXPECT_EQ(other.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  EXPECT_FALSE(other.mode_status().has_active_mode());
}

// 验证：另一条链路正在锁外改名时不能用旧快照覆盖已回执的人工模式；改名后可正常保存。
TEST(IEC104LinkManagerTest, ModeWriteCannotRaceAnotherLinksPersistedRename) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto db = dir.path() / "config.db";
  {
    LinkManager mgr("IEC104", db);
    mgr.setDataCenterStub(stub);
    IEC104Proto::LinkInfo link, renamed;
    ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("rename"), &renamed).ok());
    ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("switch"), &link).ok());
    const auto request = MakeModeRequest(link, IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    std::future<grpc::Status> concurrent;
    EXPECT_CALL(*stub, RenameConnection(_, _, _))
        .WillOnce(Invoke([&](grpc::ClientContext*, const DataCenterProto::RenameConnectionRequest& rename,
                             DataCenterProto::ConnectionInfo* response) {
          concurrent = std::async(std::launch::async, [&] { return mgr.SetCommunicationMode(request, &link); });
          // 在改名期间应直接拒绝，避免回归时互相等待导致整个用例挂起。
          EXPECT_EQ(concurrent.wait_for(std::chrono::seconds(2)), std::future_status::ready);
          return state.RenameConnection(rename, response);
        }));
    ASSERT_TRUE(mgr.RenameLink("rename", "renamed", &renamed).ok());
    ASSERT_TRUE(concurrent.valid());
    EXPECT_EQ(concurrent.get().error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    ASSERT_TRUE(mgr.SetCommunicationMode(request, &link).ok());
  }
  LinkManager restored("IEC104", db);
  restored.setDataCenterStub(stub);
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored.GetLink("renamed", &info).ok());
  ASSERT_TRUE(restored.GetLink("switch", &info).ok());
  EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
}

// 验证：运行时仍禁止通过整份配置修改模式，停止后更新仍保持 STOPPED，原连接编号不变。
TEST(IEC104LinkManagerTest, UpsertLinkUpdateKeepsStoppedWhenPointTableReady) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  const auto port = AllocateFreeTcpPort();
  auto createReq = MakeServerLinkReq("conn-update", "127.0.0.1", port);
  IEC104Proto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(createReq, &created).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-update");
  *ptReq.add_points() = MakePoint("A", 100);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-update").ok());

  auto updateReq = MakeServerLinkReq("conn-update", "127.0.0.1", port);
  updateReq.set_create_only(false);
  updateReq.mutable_config()->set_ca(2);
  updateReq.mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);

  IEC104Proto::LinkInfo updated;
  EXPECT_EQ(mgr.UpsertLink(updateReq, &updated).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  ASSERT_TRUE(mgr.GetLink("conn-update", &updated).ok());
  EXPECT_EQ(updated.state(), IEC104Proto::LINK_STATE_RUNNING);
  EXPECT_EQ(updated.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_STANDARD);
  ASSERT_TRUE(mgr.StopLink("conn-update").ok());
  ASSERT_TRUE(mgr.UpsertLink(updateReq, &updated).ok());
  EXPECT_EQ(updated.config().ca(), 2);

  IEC104Proto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-update", &got).ok());
  EXPECT_EQ(got.conn_id(), created.conn_id());
  EXPECT_EQ(got.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  EXPECT_EQ(got.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_TRUE(got.last_error().empty());
}

// 验证：RenameLink 保留 conn_id，关闭旧名报文订阅，新名仍可操作点表与启停。
TEST(IEC104LinkManagerTest, RenameLinkKeepsConnIdAndMovesPointTable) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  const auto port = AllocateFreeTcpPort();
  auto createReq = MakeServerLinkReq("conn-old", "0.0.0.0", port);
  IEC104Proto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(createReq, &created).ok());

  std::shared_ptr<IEC104::FrameCapture> oldCapture;
  ASSERT_TRUE(mgr.GetFrameCapture("conn-old", oldCapture).ok());
  auto oldSubscription = oldCapture->Subscribe();
  ASSERT_TRUE(oldSubscription);

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-old");
  auto *telemetryPoint = ptReq.add_points();
  *telemetryPoint = MakePoint("A", 100);
  // 历史低地址点必须明确遥测业务类型，才能作为 FLOAT 临时模拟输入。
  telemetryPoint->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StopLink("conn-old").ok());

  IEC104Proto::SetSimulationValuesRequest simulated;
  simulated.set_conn_name("conn-old");
  auto *simulatedPoint = simulated.add_points();
  simulatedPoint->set_tag("A");
  simulatedPoint->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  simulatedPoint->set_double_value(12.0);
  IEC104Proto::SimulationSnapshot simulatedSnapshot;
  const auto simulationStatus = mgr.SetSimulationValues(simulated, &simulatedSnapshot);
  ASSERT_TRUE(simulationStatus.ok()) << simulationStatus.error_message();
  IEC104Proto::SimulationPeriodicReportRequest periodic;
  periodic.set_conn_name("conn-old");
  periodic.set_enabled(true);
  periodic.set_interval_seconds(5);
  IEC104Proto::SimulationPeriodicStatus periodicStatus;
  ASSERT_TRUE(mgr.SetSimulationPeriodicReport(periodic, &periodicStatus).ok());

  IEC104Proto::LinkInfo renamed;
  auto aggregate = mgr.AllFrameCapture()->Subscribe();
  ASSERT_TRUE(aggregate);
  ASSERT_TRUE(mgr.RenameLink("conn-old", "conn-new", &renamed).ok());
  EXPECT_FALSE(oldCapture->Subscribe());
  std::shared_ptr<IEC104::FrameCapture> newCapture;
  ASSERT_TRUE(mgr.GetFrameCapture("conn-new", newCapture).ok());
  auto newSubscription = newCapture->Subscribe();
  ASSERT_TRUE(newSubscription);
  newCapture->Publish(IEC104Proto::FRAME_EVENT_KIND_RX, std::array<uint8_t, 2>{0x68, 0x00});
  EXPECT_FALSE(oldSubscription->Read([] { return true; }));
  EXPECT_TRUE(newSubscription->Read([] { return true; }));
  auto renamedFrame = aggregate->Read([] { return true; });
  ASSERT_TRUE(renamedFrame);
  EXPECT_EQ(renamedFrame->conn_name(), "conn-new");
  EXPECT_EQ(renamedFrame->conn_id(), created.conn_id());
  EXPECT_EQ(renamed.conn_id(), created.conn_id());
  EXPECT_EQ(renamed.config().conn_name(), "conn-new");
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("conn-new", &periodicStatus).ok());
  EXPECT_TRUE(periodicStatus.enabled());
  EXPECT_EQ(periodicStatus.conn_name(), "conn-new");
  EXPECT_EQ(mgr.GetSimulationPeriodicStatus("conn-old", &periodicStatus).error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_FALSE(state.HasConnection("IEC104", "conn-old"));
  EXPECT_TRUE(state.HasConnection("IEC104", "conn-new"));

  IEC104Proto::LinkInfo oldInfo;
  auto oldStatus = mgr.GetLink("conn-old", &oldInfo);
  EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

  IEC104Proto::ListLinksResponse listResp;
  ASSERT_TRUE(mgr.ListLinks(&listResp).ok());
  ASSERT_EQ(listResp.links_size(), 1);
  EXPECT_EQ(listResp.links(0).config().conn_name(), "conn-new");

  IEC104Proto::PointTable pointTable;
  ASSERT_TRUE(mgr.GetPointTable("conn-new", &pointTable).ok());
  ASSERT_EQ(pointTable.points_size(), 1);
  EXPECT_EQ(pointTable.points(0).tag(), "A");

  IEC104Proto::UpsertPointTableRequest ptUpdateReq;
  ptUpdateReq.set_conn_name("conn-new");
  *ptUpdateReq.add_points() = MakePoint("B", 101);
  ptUpdateReq.set_replace(false);
  ASSERT_TRUE(mgr.UpsertPointTable(ptUpdateReq).ok());

  ASSERT_TRUE(mgr.GetPointTable("conn-new", &pointTable).ok());
  ASSERT_EQ(pointTable.points_size(), 2);
  EXPECT_EQ(pointTable.points(0).tag(), "A");
  EXPECT_EQ(pointTable.points(1).tag(), "B");

  ASSERT_TRUE(mgr.StartLink("conn-new").ok());
  ASSERT_TRUE(mgr.StopLink("conn-new").ok());
  ASSERT_TRUE(mgr.DeleteLink("conn-new").ok());
  EXPECT_FALSE(state.HasConnection("IEC104", "conn-new"));
}

// 验证：RenameLink 在目标名字已存在时返回 ALREADY_EXISTS。
TEST(IEC104LinkManagerTest, RenameLinkRejectsWhenNewConnNameExists) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  IEC104Proto::LinkInfo oldInfo;
  ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("conn-old"), &oldInfo).ok());
  IEC104Proto::LinkInfo newInfo;
  ASSERT_TRUE(mgr.UpsertLink(MakeClientLinkReq("conn-new"), &newInfo).ok());

  IEC104Proto::LinkInfo renamed;
  auto status = mgr.RenameLink("conn-old", "conn-new", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：RenameLink 在旧名字不存在时返回 NOT_FOUND。
TEST(IEC104LinkManagerTest, RenameLinkRejectsWhenOldConnNameMissing) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  IEC104Proto::LinkInfo info;
  auto status = mgr.RenameLink("missing", "conn-new", &info);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：运行中的链路不允许 RenameLink。
TEST(IEC104LinkManagerTest, RenameLinkRejectsWhenLinkRunning) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto createReq = MakeServerLinkReq("conn-running-rename", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(createReq, &created).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-running-rename");
  *ptReq.add_points() = MakePoint("A", 100);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-running-rename").ok());

  IEC104Proto::LinkInfo renamed;
  auto status = mgr.RenameLink("conn-running-rename", "conn-renamed", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  ASSERT_TRUE(mgr.StopLink("conn-running-rename").ok());
}

// 验证：通信模式随链路配置与点表落盘，新实例恢复时仍会自动恢复链路连接功能。
TEST(IEC104LinkManagerTest, LoadPersistedConfigAutoStartsRestoredReadyLink) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  const auto port = AllocateFreeTcpPort();
  uint32_t connId = 0;
  {
    LinkManager mgr("IEC104", configDbPath);
    mgr.setDataCenterStub(stub);

    auto req = MakeServerLinkReq("conn-persist", "0.0.0.0", port);
    req.mutable_config()->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
    connId = info.conn_id();

    IEC104Proto::UpsertPointTableRequest ptReq;
    ptReq.set_conn_name("conn-persist");
    *ptReq.add_points() = MakePoint("A", 100);
    ptReq.set_replace(true);
    ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
    ASSERT_TRUE(mgr.StopLink("conn-persist").ok());
  }

  {
    LinkManager mgr("IEC104", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.GetLink("conn-persist", &info).ok());
    EXPECT_EQ(info.conn_id(), connId);
    EXPECT_EQ(info.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
    EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_RUNNING);
    EXPECT_TRUE(info.last_error().empty());

    IEC104Proto::PointTable pointTable;
    ASSERT_TRUE(mgr.GetPointTable("conn-persist", &pointTable).ok());
    ASSERT_EQ(pointTable.points_size(), 1);
    EXPECT_EQ(pointTable.points(0).tag(), "A");

    ASSERT_TRUE(mgr.StopLink("conn-persist").ok());
  }
}

namespace {
class IEC104ServerBindRetryTest : public testing::Test {
protected:
  void SetUp() override {
    restored_.setDataCenterStub(stub_);
    IEC104LinkManagerTestPeer::SetStartTransport(restored_, [this](IEC104::TcpLink& link, boost::system::error_code* bindError, bool retrying) {
      if (retrying) {
        ++retryAttempts_;
      }
      if (addressUnavailable_) {
        EXPECT_NE(bindError, nullptr);
        if (bindError) {
          *bindError = boost::system::errc::make_error_code(boost::system::errc::address_not_available);
        }
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "监听器绑定失败");
      }
      return link.Start(bindError, retrying);
    });
  }

  void PersistServer(uint16_t port) {
    LinkManager mgr("IEC104", configDbPath_);
    mgr.setDataCenterStub(stub_);

    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq(kConnName, "127.0.0.1", port), &info).ok());
    IEC104Proto::UpsertPointTableRequest pointReq;
    pointReq.set_conn_name(kConnName);
    pointReq.set_replace(true);
    *pointReq.add_points() = MakePoint("A", 100);
    ASSERT_TRUE(mgr.UpsertPointTable(pointReq).ok());
  }

  static constexpr char kConnName[] = "server-bind-retry";
  ScopedTempDir dir_;
  const std::filesystem::path configDbPath_ = dir_.path() / "config.db";
  FakeDataCenterState state_;
  const std::shared_ptr<DataCenterProto::DataCenterService::StubInterface> stub_ = MakeStub(&state_);
  bool addressUnavailable_ = false;
  int retryAttempts_ = 0;
  LinkManager restored_{"IEC104", configDbPath_};
};
}  // 命名空间结束

// 验证：恢复时监听地址不可用，地址可用后在原端点实际监听并确认 STARTDT。
TEST_F(IEC104ServerBindRetryTest, RestoredServerListensWhenAddressBecomesAvailable) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  const auto port = AllocateFreeTcpPort();
  ASSERT_NO_FATAL_FAILURE(PersistServer(port));
  addressUnavailable_ = true;
  restored_.LoadPersistedConfig();

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_THAT(info.last_error(), testing::HasSubstr("地址不可用"));
  EXPECT_THAT(info.last_error(), testing::HasSubstr("重试"));
  EXPECT_EQ(info.config().local().ip(), "127.0.0.1");
  EXPECT_EQ(info.config().local().port(), port);

  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 1);
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_THAT(info.last_error(), testing::HasSubstr("重试"));

  addressUnavailable_ = false;
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 2);
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_RUNNING);
  EXPECT_TRUE(info.last_error().empty());

  asio::io_context io;
  tcp::socket client(io);
  boost::system::error_code ec;
  client.connect(tcp::endpoint(asio::ip::address_v4::loopback(), port), ec);
  ASSERT_FALSE(ec) << ec.message();

  constexpr std::array<uint8_t, 6> startDtAct{0x68, 0x04, 0x07, 0x00, 0x00, 0x00};
  constexpr std::array<uint8_t, 6> startDtCon{0x68, 0x04, 0x0b, 0x00, 0x00, 0x00};
  asio::write(client, asio::buffer(startDtAct), ec);
  ASSERT_FALSE(ec) << ec.message();

  std::array<uint8_t, 6> response{};
  boost::system::error_code readError = asio::error::timed_out;
  asio::async_read(client, asio::buffer(response), [&readError](const boost::system::error_code& error, std::size_t) {
    readError = error;
  });
  io.run_for(std::chrono::seconds(2));
  EXPECT_FALSE(readError) << "读取 STARTDT_CON 失败：" << readError.message();
  EXPECT_EQ(response, startDtCon);
  client.close(ec);
  io.run();

  ASSERT_TRUE(restored_.StopLink(kConnName).ok());
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 2);
}

// 验证：等待期间手动停止链路，地址可用后配置重载和后台重试均不启动链路。
TEST_F(IEC104ServerBindRetryTest, StopLinkCancelsPendingServerBind) {
  ASSERT_NO_FATAL_FAILURE(PersistServer(AllocateFreeTcpPort()));
  addressUnavailable_ = true;
  restored_.LoadPersistedConfig();

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_THAT(info.last_error(), testing::HasSubstr("重试"));
  ASSERT_TRUE(restored_.StopLink(kConnName).ok());

  addressUnavailable_ = false;
  restored_.LoadPersistedConfig();
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 0);
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_THAT(info.last_error(), testing::Not(testing::HasSubstr("重试")));
}

// 验证：自动恢复时实际端口被占用，端口释放后也不会由后台启动链路。
TEST_F(IEC104ServerBindRetryTest, OccupiedServerPortDoesNotScheduleRetry) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  asio::io_context io;
  tcp::acceptor external(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0), false);
  ASSERT_NO_FATAL_FAILURE(PersistServer(external.local_endpoint().port()));
  restored_.LoadPersistedConfig();

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_THAT(info.last_error(), testing::HasSubstr("绑定失败"));
  EXPECT_THAT(info.last_error(), testing::Not(testing::HasSubstr("重试")));
  const auto bindError = info.last_error();

  external.close();
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 0);
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_EQ(info.last_error(), bindError);
}

// 验证：等待地址期间端口被占用，重试报告绑定失败并取消后续重试。
TEST_F(IEC104ServerBindRetryTest, OccupiedServerPortEndsPendingRetry) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  asio::io_context io;
  tcp::acceptor external(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0), false);
  ASSERT_NO_FATAL_FAILURE(PersistServer(external.local_endpoint().port()));
  addressUnavailable_ = true;
  restored_.LoadPersistedConfig();

  addressUnavailable_ = false;
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 1);

  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored_.GetLink(kConnName, &info).ok());
  EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_STOPPED);
  EXPECT_THAT(info.last_error(), testing::HasSubstr("绑定失败"));
  EXPECT_THAT(info.last_error(), testing::Not(testing::HasSubstr("重试")));

  external.close();
  restored_.RetryPendingServerBinds();
  EXPECT_EQ(retryAttempts_, 1);
}

// 验证：RenameLink 落盘后，新实例恢复时仅保留新名字且点表仍可读取。
TEST(IEC104LinkManagerTest, LoadPersistedConfigKeepsRenamedLink) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  uint32_t connId = 0;
  {
    LinkManager mgr("IEC104", configDbPath);
    mgr.setDataCenterStub(stub);

    auto req = MakeServerLinkReq("conn-old-persist", "0.0.0.0", AllocateFreeTcpPort());
    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
    connId = info.conn_id();

    IEC104Proto::UpsertPointTableRequest ptReq;
    ptReq.set_conn_name("conn-old-persist");
    *ptReq.add_points() = MakePoint("A", 100);
    ptReq.set_replace(true);
    ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
    ASSERT_TRUE(mgr.RenameLink("conn-old-persist", "conn-new-persist", &info).ok());
    ASSERT_TRUE(mgr.StopLink("conn-new-persist").ok());
  }

  {
    LinkManager mgr("IEC104", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    IEC104Proto::LinkInfo info;
    auto oldStatus = mgr.GetLink("conn-old-persist", &info);
    EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

    ASSERT_TRUE(mgr.GetLink("conn-new-persist", &info).ok());
    EXPECT_EQ(info.conn_id(), connId);

    IEC104Proto::PointTable pointTable;
    ASSERT_TRUE(mgr.GetPointTable("conn-new-persist", &pointTable).ok());
    ASSERT_EQ(pointTable.points_size(), 1);
    EXPECT_EQ(pointTable.points(0).tag(), "A");

    ASSERT_TRUE(mgr.StopLink("conn-new-persist").ok());
  }
}

// 验证：停止态链路的点表增量更新会合并并同步完整 tags 到 DataCenter。
TEST(IEC104LinkManagerTest, UpsertPointTableMergesAndSendsTagsWhenStopped) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-pt", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  const auto connId = info.conn_id();
  InSequence seq;
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Invoke([connId](grpc::ClientContext*,
                                const DataCenterProto::UpsertConnTagsRequest& req,
                                DataCenterProto::Empty*) {
        EXPECT_EQ(req.conn_id(), connId);
        EXPECT_TRUE(req.replace());
        std::vector<std::string> tags(req.tags().begin(), req.tags().end());
        EXPECT_THAT(tags, ::testing::ElementsAre("A", "B", "__time_sync__"));
        return grpc::Status::OK;
      }));
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Invoke([connId](grpc::ClientContext*,
                                const DataCenterProto::UpsertConnTagsRequest& req,
                                DataCenterProto::Empty*) {
        EXPECT_EQ(req.conn_id(), connId);
        EXPECT_TRUE(req.replace());
        std::vector<std::string> tags(req.tags().begin(), req.tags().end());
        EXPECT_THAT(tags, ::testing::ElementsAre("A", "B", "C", "__time_sync__"));
        return grpc::Status::OK;
      }));

  IEC104Proto::UpsertPointTableRequest pt1;
  pt1.set_conn_name("conn-pt");
  *pt1.add_points() = MakePoint("A", 100);
  *pt1.add_points() = MakePoint("B", 101);
  pt1.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pt1).ok());

  ASSERT_TRUE(mgr.StopLink("conn-pt").ok());

  IEC104Proto::UpsertPointTableRequest pt2;
  pt2.set_conn_name("conn-pt");
  *pt2.add_points() = MakePoint("C", 102);
  pt2.set_replace(false);
  ASSERT_TRUE(mgr.UpsertPointTable(pt2).ok());

  IEC104Proto::PointTable out;
  ASSERT_TRUE(mgr.GetPointTable("conn-pt", &out).ok());
  ASSERT_EQ(out.points_size(), 3);
  EXPECT_EQ(out.points(0).tag(), "A");
  EXPECT_EQ(out.points(1).tag(), "B");
  EXPECT_EQ(out.points(2).tag(), "C");
}

// 验证按类型和地址分类过滤、十六进制搜索、翻页、版本失效及旧版本保存保护。
TEST(IEC104LinkManagerTest, PagesAcrossTheWholeTableAndRejectsStaleEdits) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  IEC104Proto::LinkInfo link;
  ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq("paged", "0.0.0.0", AllocateFreeTcpPort()), &link).ok());
  IEC104Proto::UpsertPointTableRequest points;
  points.set_conn_name("paged");
  points.set_replace(true);
  *points.add_points() = MakePoint("Power-A", 0x4002);
  *points.add_points() = MakePoint("Power-B", 0x4001);
  *points.add_points() = MakeBoolPoint("状态", 1);
  *points.add_points() = MakePoint("自定义", 0x5001);
  ASSERT_TRUE(mgr.UpsertPointTable(points).ok());

  IEC104Proto::PointTable full;
  ASSERT_TRUE(mgr.GetPointTable("paged", &full).ok());
  ASSERT_EQ(full.points_size(), 4);
  ASSERT_FALSE(full.page().revision().empty());
  IEC104Proto::PointPageQuery query;
  query.set_limit(1);
  query.set_point_type(IEC104Proto::POINT_TYPE_FLOAT);
  query.set_ioa_category(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  query.set_search("  power  ");
  query.set_sort("ascend");
  IEC104Proto::PointTable page;
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  EXPECT_EQ(page.page().revision(), full.page().revision());
  EXPECT_EQ(page.page().total(), 2u);
  EXPECT_EQ(page.page().point_count(), 4u);
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).tag(), "Power-B");
  query.set_offset(1);
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).SerializeAsString(), full.points(0).SerializeAsString());
  query.set_offset(0);
  query.set_search("0x004001");
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).ioa(), 0x4001u);
  query.set_ioa_category(IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED);
  query.set_search("20481");
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).tag(), "自定义");
  query.Clear();
  query.set_limit(10);
  query.mutable_selection();
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  EXPECT_EQ(page.page().unfiltered_total(), 4u);
  EXPECT_EQ(page.page().total(), 0u);
  for (const auto *tag : {"POWER-A", "状态", "状态", "不存在"}) query.mutable_selection()->add_tags(tag);
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).tag(), "状态");
  while (query.selection().tags_size() < 513) query.mutable_selection()->add_tags("状态");
  EXPECT_EQ(mgr.GetPointTable("paged", &page, &query).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  query.clear_selection();
  points.set_expected_revision(full.page().revision());
  points.clear_points();
  std::string savedRevision;
  ASSERT_TRUE(mgr.UpsertPointTable(points, &savedRevision).ok());
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _)).Times(0);
  EXPECT_EQ(mgr.UpsertPointTable(points).error_code(), grpc::StatusCode::ABORTED);
  ASSERT_TRUE(mgr.GetPointTable("paged", &page, &query).ok());
  EXPECT_NE(page.page().revision(), full.page().revision());
  EXPECT_EQ(page.page().revision(), savedRevision);
  EXPECT_EQ(page.page().total(), 0u);
  EXPECT_TRUE(page.points().empty());
}

// 验证：点表更新时连接不存在会返回 NOT_FOUND。
TEST(IEC104LinkManagerTest, UpsertPointTableReturnsNotFoundWhenMissing) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  EXPECT_CALL(*stub, UpsertConnTags(_, _, _)).Times(0);

  IEC104Proto::UpsertPointTableRequest req;
  req.set_conn_name("missing");
  *req.add_points() = MakePoint("A", 1);
  req.set_replace(true);

  auto st = mgr.UpsertPointTable(req);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：handleClientPointValue 在连接不存在时返回 NOT_FOUND。
TEST(IEC104LinkManagerTest, HandleClientPointValueRejectsMissingLink) {
  LinkManager mgr("IEC104");
  PointValue pv;
  pv.ioa = 1;
  pv.type = IEC104Proto::POINT_TYPE_FLOAT;
  pv.doubleValue = 10.0;
  auto st = IEC104LinkManagerTestPeer::HandleClientPointValue(mgr, "missing", pv);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：handleClientPointValue 支持死区过滤与质量映射。
TEST(IEC104LinkManagerTest, HandleClientPointValueDeadbandAndQuality) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-dead", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-dead");
  auto *p = ptReq.add_points();
  *p = MakePoint("A", 10);
  p->set_deadband(1.0);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  PointValue pv;
  pv.ioa = 10;
  pv.type = IEC104Proto::POINT_TYPE_FLOAT;
  pv.doubleValue = 5.0;
  pv.quality = 0;
  pv.tsMs = 100;
  ASSERT_TRUE(IEC104LinkManagerTestPeer::HandleClientPointValue(mgr, "conn-dead", pv).ok());

  // 小于死区的变化应被过滤。
  pv.doubleValue = 5.5;
  auto st = IEC104LinkManagerTestPeer::HandleClientPointValue(mgr, "conn-dead", pv);
  EXPECT_TRUE(st.ok());

  DataCenterProto::GetLatestRequest reqLatest;
  reqLatest.set_conn_id(info.conn_id());
  reqLatest.add_tags("A");
  DataCenterProto::GetLatestResponse resp;
  ASSERT_TRUE(state.GetLatest(reqLatest, &resp).ok());
  ASSERT_EQ(resp.updates_size(), 1);
  EXPECT_EQ(resp.updates(0).quality(), DataCenterProto::QUALITY_GOOD);
}

// 验证：十进制变化量精确等于死区时必须上报，不能被二进制浮点残差误过滤。
TEST(IEC104LinkManagerTest, HandleClientPointValueReportsAtExactDecimalDeadbandBoundary) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-decimal-deadband", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-decimal-deadband");
  auto *point = ptReq.add_points();
  *point = MakePoint("decimal-boundary", 20);
  point->set_deadband(1.0);
  point->set_deadband_decimal("0.2");
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  PointValue value;
  value.ioa = 20;
  value.type = IEC104Proto::POINT_TYPE_FLOAT;
  value.doubleValue = 0.1;
  value.quality = 0;
  ASSERT_TRUE(IEC104LinkManagerTestPeer::HandleClientPointValue(
                  mgr, "conn-decimal-deadband", value)
                  .ok());
  ASSERT_EQ(state.GetPublishCount(info.conn_id(), "decimal-boundary"), 1u);

  value.doubleValue = 0.3;
  ASSERT_TRUE(IEC104LinkManagerTestPeer::HandleClientPointValue(
                  mgr, "conn-decimal-deadband", value)
                  .ok());
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "decimal-boundary"), 2u);
  const auto published =
      state.GetPublishedUpdates(info.conn_id(), "decimal-boundary");
  ASSERT_EQ(published.size(), 2u);
  EXPECT_EQ(published[0].value().kind_case(),
            DataCenterProto::PointValue::kDecimalValue);
  EXPECT_EQ(published[0].value().decimal_value(),
            "0.10000000000000000000");
  EXPECT_EQ(published[1].value().decimal_value(),
            "0.30000000000000000000");
}

// 验证：IEC104 点表中的非法十进制倍率配置会被拒绝，不能回退旧 double。
TEST(IEC104LinkManagerTest, UpsertPointTableRejectsInvalidDecimalScale) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-invalid-decimal", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest pointTable;
  pointTable.set_conn_name("conn-invalid-decimal");
  auto *point = pointTable.add_points();
  *point = MakePoint("invalid-scale", 21);
  point->set_scale(1.0);
  point->set_scale_decimal("1.2.3");

  const auto status = mgr.UpsertPointTable(pointTable);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_NE(status.error_message().find("十进制"), std::string::npos);
}

// 验证：handleClientPointValue 支持 BOOL 点上送与错误质量。
TEST(IEC104LinkManagerTest, HandleClientPointValuePublishesBool) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-bool", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-bool");
  *ptReq.add_points() = MakeBoolPoint("B", 11);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  PointValue pv;
  pv.ioa = 11;
  pv.type = IEC104Proto::POINT_TYPE_SINGLE;
  pv.boolValue = true;
  pv.quality = 0x80;
  pv.tsMs = 200;
  auto st = IEC104LinkManagerTestPeer::HandleClientPointValue(mgr, "conn-bool", pv);
  EXPECT_TRUE(st.ok());

  DataCenterProto::GetLatestRequest reqLatest;
  reqLatest.set_conn_id(info.conn_id());
  reqLatest.add_tags("B");
  DataCenterProto::GetLatestResponse resp;
  ASSERT_TRUE(state.GetLatest(reqLatest, &resp).ok());
  ASSERT_EQ(resp.updates_size(), 1);
  EXPECT_EQ(resp.updates(0).quality(), DataCenterProto::QUALITY_BAD);
}

// 验证：handleCommandValue 在从站时可同步执行设点/遥控。
TEST(IEC104LinkManagerTest, HandleCommandValueExecutesWhenSlave) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  EXPECT_CALL(*stub, ExecuteCommand(_, _, _))
      .Times(2)
      .WillRepeatedly(Invoke([&state](grpc::ClientContext*,
                                     const DataCenterProto::ExecuteCommandRequest& request,
                                     DataCenterProto::ExecuteCommandResponse* response) {
        EXPECT_EQ(request.timeout_ms(), 8000u);
        if (request.src().tag() == "F") {
          EXPECT_EQ(request.value().kind_case(),
                    DataCenterProto::PointValue::kDecimalValue);
          EXPECT_EQ(request.value().decimal_value(),
                    "3.50000000000000000000");
        }
        return state.ExecuteCommand(request, response);
      }));

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-cmd", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-cmd");
  auto* remoteAdjust = ptReq.add_points();
  *remoteAdjust = MakePoint("F", 12);
  remoteAdjust->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  auto* remoteControl = ptReq.add_points();
  *remoteControl = MakeBoolPoint("C", 13);
  remoteControl->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  CommandValue cv;
  cv.ioa = 12;
  cv.type = IEC104Proto::POINT_TYPE_FLOAT;
  cv.doubleValue = 3.5;
  auto result = IEC104LinkManagerTestPeer::HandleCommandValue(mgr, "conn-cmd", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(info.conn_id(), "F"), 1u);

  cv.ioa = 13;
  cv.type = IEC104Proto::POINT_TYPE_SINGLE;
  cv.boolValue = true;
  result = IEC104LinkManagerTestPeer::HandleCommandValue(mgr, "conn-cmd", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(info.conn_id(), "C"), 1u);
}

// 验证：handleCommandValue 在非从站时忽略命令。
TEST(IEC104LinkManagerTest, HandleCommandValueIgnoredWhenMaster) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeClientLinkReq("conn-master");
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-master");
  *ptReq.add_points() = MakePoint("F", 12);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  CommandValue cv;
  cv.ioa = 12;
  cv.type = IEC104Proto::POINT_TYPE_FLOAT;
  cv.doubleValue = 3.5;
  auto result = IEC104LinkManagerTestPeer::HandleCommandValue(mgr, "conn-master", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(info.conn_id(), "F"), 0u);
}

// 验证：handleTimeSyncCommand 忽略无效时间戳，并为默认从站设置系统时间且不发布事件。
TEST(IEC104LinkManagerTest, HandleTimeSyncCommandIgnoresInvalidTimestampAndSetsSlaveSystemClock) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  int64_t requestedTsMs = 0;
  IEC104LinkManagerTestPeer::SetSystemTimeSetter(mgr, [&requestedTsMs](int64_t tsMs) {
    requestedTsMs = tsMs;
    return grpc::Status::OK;
  });

  auto req = MakeServerLinkReq("conn-ts", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  auto st = IEC104LinkManagerTestPeer::HandleTimeSyncCommand(mgr, "conn-ts", 0);
  EXPECT_TRUE(st.ok());
  EXPECT_EQ(requestedTsMs, 0);

  st = IEC104LinkManagerTestPeer::HandleTimeSyncCommand(mgr, "conn-ts", 1000);
  EXPECT_TRUE(st.ok());
  EXPECT_EQ(requestedTsMs, 1000);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "__time_sync__"), 0u);
}

// 验证：buildInterrogationSnapshot 能从 DataCenter 最新值生成快照。
TEST(IEC104LinkManagerTest, BuildInterrogationSnapshotUsesLatest) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-snap", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-snap");
  auto *p1 = ptReq.add_points();
  *p1 = MakePoint("A", 10);
  p1->set_scale(2.0);
  p1->set_offset(1.0);
  auto *p2 = ptReq.add_points();
  *p2 = MakeBoolPoint("B", 11);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(info.conn_id());
  pub.set_tag("A");
  pub.mutable_value()->set_double_value(5.0);
  pub.set_quality(DataCenterProto::QUALITY_GOOD);
  pub.set_ts_ms(1234);
  ASSERT_TRUE(state.Publish(pub).ok());

  DataCenterProto::PublishRequest pub2;
  pub2.set_conn_id(info.conn_id());
  pub2.set_tag("B");
  pub2.mutable_value()->set_bool_value(true);
  pub2.set_quality(DataCenterProto::QUALITY_GOOD);
  pub2.set_ts_ms(1235);
  ASSERT_TRUE(state.Publish(pub2).ok());

  auto snapshot = IEC104LinkManagerTestPeer::BuildInterrogationSnapshot(mgr, "conn-snap");
  ASSERT_EQ(snapshot.size(), 2u);
}

namespace {

// 等待 DataCenter 订阅线程完成 Subscribe 注册（测试替身按调用次数计数）。
bool WaitForSubscriptionCreated(const FakeDataCenterState& state, uint32_t connId, size_t expected = 1) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (state.GetSubscriptionCreateCount(connId) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

// 下一轮 Read 入口才确认上一条业务处理结束，避免把出队、首次 SOE 或空闲 EOF 当成处理完成。
class SubscriptionProgress {
public:
  // 在订阅线程中观察流结束时的资源状态，回调须在启动订阅前设置。
  std::function<void()> onFinish;

  void Acknowledge() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++processed_;
    }
    cv_.notify_all();
  }

  bool WaitForProcessed(size_t expected) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::seconds(2), [&]() { return processed_ >= expected; });
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  size_t processed_{0};
};

class ProcessingAwareReader final : public grpc::ClientReaderInterface<DataCenterProto::PointUpdate> {
public:
  ProcessingAwareReader(std::unique_ptr<grpc::ClientReaderInterface<DataCenterProto::PointUpdate>> reader,
                        std::shared_ptr<SubscriptionProgress> progress)
      : reader_(std::move(reader)), progress_(std::move(progress)) {}

  bool Read(DataCenterProto::PointUpdate* update) override {
    if (previousReadSucceeded_) {
      progress_->Acknowledge();
    }
    previousReadSucceeded_ = reader_->Read(update);
    return previousReadSucceeded_;
  }

  bool NextMessageSize(uint32_t* size) override { return reader_->NextMessageSize(size); }
  void WaitForInitialMetadata() override { reader_->WaitForInitialMetadata(); }
  grpc::Status Finish() override {
    auto status = reader_->Finish();
    if (progress_->onFinish) {
      progress_->onFinish();
    }
    return status;
  }

private:
  std::unique_ptr<grpc::ClientReaderInterface<DataCenterProto::PointUpdate>> reader_;
  std::shared_ptr<SubscriptionProgress> progress_;
  bool previousReadSucceeded_{false};
};

std::shared_ptr<DataCenterProto::MockDataCenterServiceStub> MakeProcessingAwareStub(
    FakeDataCenterState* state, const std::shared_ptr<SubscriptionProgress>& progress) {
  auto stub = MakeStub(state);
  ON_CALL(*stub, SubscribeRaw(_, _))
      .WillByDefault(Invoke([state, progress](grpc::ClientContext* context, const DataCenterProto::SubscribeRequest& request)
                               -> grpc::ClientReaderInterface<DataCenterProto::PointUpdate>* {
        auto reader = state->Subscribe(request, context);
        if (!reader) {
          return nullptr;
        }
        return new ProcessingAwareReader(std::move(reader), progress);
      }));
  return stub;
}

// 查询指定连接已落盘的 SOE 总条数；查询失败返回 -1。
int64_t QuerySoeTotal(const LinkManager& mgr, const std::string& connName) {
  IEC104Proto::QuerySoeRequest request;
  request.set_conn_name(connName);
  IEC104Proto::QuerySoeResponse response;
  if (!mgr.QuerySoe(request, &response).ok()) {
    return -1;
  }
  return static_cast<int64_t>(response.total_count());
}

// 构造一条 DataCenter 投递给从站链路的单点遥信更新。
DataCenterProto::PointUpdate MakeSinglePointUpdate(uint32_t connId, const std::string& tag, bool value, int64_t tsMs) {
  DataCenterProto::PointUpdate update;
  update.set_src_conn_id(connId);
  update.set_src_tag(tag);
  update.set_dst_conn_id(connId);
  update.set_dst_tag(tag);
  update.mutable_value()->set_bool_value(value);
  update.set_quality(DataCenterProto::QUALITY_GOOD);
  update.set_ts_ms(tsMs);
  return update;
}

// 回环主站按顺序核对普通遥信及 SOE。用 TESTFR 确认界定本批报文，避免靠空闲等待判断是否多发。
class SinglePointMaster {
public:
  struct Frame {
    uint8_t type;
    uint32_t ioa;
    uint8_t siq;

    size_t Size() const { return type == 30 ? 23 : 16; }
  };

  void Connect(uint16_t port) {
    namespace asio = boost::asio;
    boost::system::error_code ec;
    client_.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port), ec);
    ASSERT_FALSE(ec) << ec.message();
    constexpr std::array<uint8_t, 6> start{0x68, 0x04, 0x07, 0, 0, 0};
    asio::write(client_, asio::buffer(start), ec);
    ASSERT_FALSE(ec) << ec.message();
    std::vector<uint8_t> response(6);
    ASSERT_NO_FATAL_FAILURE(Read(response));
    ASSERT_THAT(response, testing::ElementsAre(0x68, 0x04, 0x0b, 0, 0, 0));
  }

  void SendAck(uint16_t nr) {
    const std::array<uint8_t, 6> ack{0x68, 0x04, 0x01, 0, static_cast<uint8_t>(nr << 1), static_cast<uint8_t>(nr >> 7)};
    boost::system::error_code ec;
    boost::asio::write(client_, boost::asio::buffer(ack), ec);
    ASSERT_FALSE(ec) << ec.message();
    // 同一 TCP 的后续 TESTFR 响应表明 S 帧已处理完毕。
    ASSERT_NO_FATAL_FAILURE(Expect({}));
  }

  void Expect(std::initializer_list<Frame> frames, int firstSequence = -1) {
    size_t size = 0;
    for (const auto& expected : frames) {
      size += expected.Size();
    }
    std::vector<uint8_t> response(size);
    if (!response.empty()) {
      ASSERT_NO_FATAL_FAILURE(Read(response));
    }
    const auto* frame = response.data();
    for (const auto& expected : frames) {
      SCOPED_TRACE(frame - response.data());
      ASSERT_EQ(frame[0], 0x68);
      ASSERT_EQ(frame[1], expected.Size() - 2);
      if (firstSequence >= 0) {
        EXPECT_EQ(frame[2] | (frame[3] << 8), firstSequence << 1);
        ++firstSequence;
      }
      EXPECT_EQ(frame[6], expected.type);
      EXPECT_EQ(frame[7] & 0x7F, 1);
      EXPECT_EQ(frame[8], 3);
      EXPECT_EQ(static_cast<uint32_t>(frame[12] | (frame[13] << 8) | (frame[14] << 16)), expected.ioa);
      EXPECT_EQ(frame[15], expected.siq);
      frame += expected.Size();
    }
    // 收齐预期 I 帧后再发 TESTFR，防止响应先于异步入队的变位报文抵达。
    constexpr std::array<uint8_t, 6> test{0x68, 0x04, 0x43, 0, 0, 0};
    boost::system::error_code ec;
    boost::asio::write(client_, boost::asio::buffer(test), ec);
    ASSERT_FALSE(ec) << ec.message();
    std::vector<uint8_t> confirmation(test.size());
    ASSERT_NO_FATAL_FAILURE(Read(confirmation));
    EXPECT_THAT(confirmation, testing::ElementsAre(0x68, 0x04, 0x83, 0, 0, 0));
  }

private:
  void Read(std::vector<uint8_t>& response) {
    boost::system::error_code readError = boost::asio::error::timed_out;
    boost::asio::async_read(client_, boost::asio::buffer(response),
                            [&readError](auto error, std::size_t) { readError = error; });
    io_.run_for(std::chrono::seconds(2));
    if (!io_.stopped()) {
      boost::system::error_code ec;
      client_.close(ec);
      io_.run();
    }
    io_.restart();
    ASSERT_FALSE(readError) << "读取遥信报文失败：" << readError.message();
  }

  boost::asio::io_context io_;
  boost::asio::ip::tcp::socket client_{io_};
};

void ExpectSoeOnActivation(uint16_t port, bool expectReplay) {
  SinglePointMaster master;
  ASSERT_NO_FATAL_FAILURE(master.Connect(port));
  if (expectReplay) {
    master.Expect({{30, 9, 0xC1}});
  } else {
    master.Expect({});
  }
}

}  // 命名空间结束

// 验证：自动进入兼容后同值切回和人工双向切换均保留 TCP、发送序号与数据订阅，重连读取人工配置。
TEST(IEC104LinkManagerTest, SwitchesLiveModeWithoutResettingConnectionOrLosingHistory) {
  constexpr auto standard = IEC104Proto::COMMUNICATION_MODE_STANDARD;
  constexpr auto compatible = IEC104Proto::COMMUNICATION_MODE_COMPATIBLE;
  constexpr auto name = "mode-live";
  const auto port = AllocateFreeTcpPort();
  ScopedTempDir dir;
  FakeDataCenterState state;
  const auto db = dir.path() / "config.db";
  {
    LinkManager mgr("IEC104", db);
    mgr.setDataCenterStub(MakeStub(&state));
    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq(name, "127.0.0.1", port), &info).ok());
    IEC104Proto::UpsertPointTableRequest points;
    points.set_conn_name(name);
    *points.add_points() = MakeBoolPoint("DI", 9);
    points.mutable_points(0)->set_soe_enabled(false);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
    ASSERT_TRUE(mgr.StartLink(name).ok());
    ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));
    ASSERT_TRUE(mgr.SetCommunicationMode(MakeModeRequest(info, compatible), &info).ok());
    EXPECT_EQ(info.state(), IEC104Proto::LINK_STATE_RUNNING);
    EXPECT_FALSE(info.mode_status().has_active_mode());

    SinglePointMaster first;
    ASSERT_NO_FATAL_FAILURE(first.Connect(port));
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    EXPECT_EQ(info.mode_status().active_mode(), compatible);
    ASSERT_TRUE(mgr.SetCommunicationMode(MakeModeRequest(info, standard), &info).ok());
    ASSERT_TRUE(info.mode_status().has_active_mode());
    EXPECT_EQ(info.mode_status().active_mode(), standard);

    // 同时保持另一条标准链路在线，核对自动兼容与手动操作的作用范围。
    constexpr auto otherName = "mode-other";
    const auto otherPort = AllocateFreeTcpPort();
    IEC104Proto::LinkInfo other;
    ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq(otherName, "127.0.0.1", otherPort), &other).ok());
    points.set_conn_name(otherName);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
    ASSERT_TRUE(mgr.StartLink(otherName).ok());
    SinglePointMaster independent;
    ASSERT_NO_FATAL_FAILURE(independent.Connect(otherPort));

    IEC104Proto::SetSimulationValuesRequest simulation;
    simulation.set_conn_name(name);
    auto* point = simulation.add_points();
    point->set_tag("DI");
    point->set_type(IEC104Proto::POINT_TYPE_SINGLE);
    point->set_bool_value(true);
    IEC104Proto::SimulationSnapshot snapshot;
    ASSERT_TRUE(mgr.SetSimulationValues(simulation, &snapshot).ok());
    ASSERT_TRUE(mgr.ApplySimulationValues(name).ok());
    ASSERT_NO_FATAL_FAILURE(first.Expect({{1, 9, 1}}, 0));
    ASSERT_NO_FATAL_FAILURE(first.SendAck(9));
    IEC104Proto::ListLinksResponse list;
    ASSERT_TRUE(mgr.ListLinks(&list).ok());
    ASSERT_EQ(list.links_size(), 2);
    const int target = list.links(0).conn_id() == info.conn_id() ? 0 : 1;
    ASSERT_EQ(list.links(target).conn_id(), info.conn_id());
    info = list.links(target);
    const auto& untouched = list.links(1 - target);
    EXPECT_EQ(untouched.conn_id(), other.conn_id());
    ASSERT_TRUE(untouched.mode_status().has_active_mode());
    EXPECT_EQ(untouched.mode_status().active_mode(), standard);
    EXPECT_FALSE(untouched.mode_status().automatic());
    EXPECT_EQ(untouched.mode_status().counts_size(), 0);
    EXPECT_EQ(info.config().communication_mode(), standard);
    EXPECT_EQ(info.mode_status().active_mode(), compatible);
    EXPECT_TRUE(info.mode_status().automatic());
    EXPECT_GT(info.mode_status().last_auto_switch_unix_ms(), 0);
    ASSERT_EQ(info.mode_status().counts_size(), 1);
    EXPECT_EQ(info.mode_status().counts(0).count(), 1u);

    ASSERT_TRUE(mgr.SetCommunicationMode(MakeModeRequest(info, standard), &info).ok());
    EXPECT_EQ(info.mode_status().active_mode(), standard);
    EXPECT_FALSE(info.mode_status().automatic());
    ASSERT_NO_FATAL_FAILURE(first.SendAck(1));
    ASSERT_TRUE(mgr.ApplySimulationValues(name).ok());
    ASSERT_NO_FATAL_FAILURE(first.Expect({{1, 9, 1}}, 1));
    ASSERT_NO_FATAL_FAILURE(first.SendAck(9));
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    EXPECT_TRUE(info.mode_status().automatic());

    // 主站新连接替换旧连接，自动兼容到此为止；本次模块运行的诊断仍可追溯。
    SinglePointMaster next;
    ASSERT_NO_FATAL_FAILURE(next.Connect(port));
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    ASSERT_TRUE(info.mode_status().has_active_mode());
    EXPECT_EQ(info.mode_status().active_mode(), standard);
    EXPECT_FALSE(info.mode_status().automatic());
    ASSERT_EQ(info.mode_status().counts_size(), 1);
    EXPECT_EQ(info.mode_status().counts(0).count(), 2u);
    ASSERT_TRUE(mgr.SetCommunicationMode(MakeModeRequest(info, compatible), &info).ok());
    EXPECT_EQ(info.mode_status().active_mode(), compatible);
    // 将目录作为数据库文件以稳定触发保存失败，之前已成功保存的兼容配置必须保留。
    IEC104LinkManagerTestPeer::SetLinkStorePath(mgr, dir.path());
    EXPECT_FALSE(mgr.SetCommunicationMode(MakeModeRequest(info, standard), &info).ok());
    IEC104LinkManagerTestPeer::SetLinkStorePath(mgr, db);
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    EXPECT_EQ(info.config().communication_mode(), compatible);
    EXPECT_EQ(info.mode_status().active_mode(), compatible);
    ASSERT_NO_FATAL_FAILURE(next.Expect({}));
    EXPECT_EQ(state.GetSubscriptionCreateCount(info.conn_id()), 1u);
    ASSERT_TRUE(mgr.StopLink(name).ok());
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    EXPECT_FALSE(info.mode_status().has_active_mode());
    ASSERT_EQ(info.mode_status().counts_size(), 1);
    EXPECT_EQ(info.mode_status().counts(0).count(), 2u);
    const auto lastSwitch = info.mode_status().last_auto_switch_unix_ms();
    ASSERT_TRUE(mgr.StartLink(name).ok());
    SinglePointMaster restarted;
    ASSERT_NO_FATAL_FAILURE(restarted.Connect(port));
    ASSERT_TRUE(mgr.GetLink(name, &info).ok());
    ASSERT_TRUE(info.mode_status().has_active_mode());
    EXPECT_EQ(info.mode_status().active_mode(), compatible);
    EXPECT_FALSE(info.mode_status().automatic());
    ASSERT_EQ(info.mode_status().counts_size(), 1);
    EXPECT_EQ(info.mode_status().counts(0).count(), 2u);
    EXPECT_EQ(info.mode_status().last_auto_switch_unix_ms(), lastSwitch);
    ASSERT_NO_FATAL_FAILURE(independent.Expect({}));
    ASSERT_TRUE(mgr.GetLink(otherName, &other).ok());
    EXPECT_EQ(other.mode_status().active_mode(), standard);
    EXPECT_EQ(other.mode_status().last_auto_switch_unix_ms(), 0);
    EXPECT_EQ(other.mode_status().counts_size(), 0);
    ASSERT_TRUE(mgr.StopLink(otherName).ok());
    ASSERT_TRUE(mgr.StopLink(name).ok());
  }

  LinkManager restored("IEC104", db);
  restored.setDataCenterStub(MakeStub(&state));
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored.GetLink(name, &info).ok());
  EXPECT_EQ(info.config().communication_mode(), compatible);
  EXPECT_EQ(info.mode_status().counts_size(), 0);
  EXPECT_EQ(info.mode_status().last_auto_switch_unix_ms(), 0);
}

// 验证：管理器直接退出时，先结束正在读取的订阅，再释放 DataCenter 客户端。
TEST(IEC104LinkManagerTest, DestructionFinishesSubscriptionBeforeReleasingDataCenterStub) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  auto stub = MakeProcessingAwareStub(&state, progress);
  const std::weak_ptr<DataCenterProto::MockDataCenterServiceStub> lifetime = stub;
  bool aliveAtFinish = false;
  progress->onFinish = [&] { aliveAtFinish = !lifetime.expired(); };

  IEC104Proto::LinkInfo info;
  {
    LinkManager mgr("IEC104", dir.path() / "config.db");
    mgr.setDataCenterStub(std::move(stub));
    constexpr auto name = "conn-shutdown";
    ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq(name, "127.0.0.1", AllocateFreeTcpPort()), &info).ok());
    IEC104Proto::UpsertPointTableRequest table;
    table.set_conn_name(name);
    *table.add_points() = MakeBoolPoint("DI-1", 9);
    ASSERT_TRUE(mgr.UpsertPointTable(table).ok());
    ASSERT_TRUE(mgr.StartLink(name).ok());
    ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));

    // 等到下一次 Read，确保 Subscribe 已返回且测试未额外持有客户端，不显式停链。
    state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", true, 1000));
    ASSERT_TRUE(progress->WaitForProcessed(1));
    ASSERT_EQ(state.GetSubscriptionCount(info.conn_id()), 1u);
  }

  EXPECT_TRUE(aliveAtFinish);
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 0u);
}

// 验证：首条遥信只建立基线，轮询重复发布同值遥信时不产生 SOE。
TEST(IEC104LinkManagerTest, RepeatedUnchangedSinglePointDoesNotFormSoe) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  auto stub = MakeProcessingAwareStub(&state, progress);

  LinkManager mgr("IEC104", dir.path() / "config.db");
  mgr.setDataCenterStub(stub);

  auto req = MakeServerLinkReq("conn-soe-stable", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-soe-stable");
  *ptReq.add_points() = MakeBoolPoint("DI-1", 9);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-soe-stable").ok());

  ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));

  // 模拟现场轮询：状态恒为合、品质恒为良好，只有时标每次都刷新。
  for (int64_t i = 0; i < 5; ++i) {
    state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", true, 1000 + i));
  }

  ASSERT_TRUE(progress->WaitForProcessed(5));
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 1u);
  EXPECT_EQ(QuerySoeTotal(mgr, "conn-soe-stable"), 0);

  ASSERT_TRUE(mgr.StopLink("conn-soe-stable").ok());
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 0u);
}

// 验证：遥信仅品质变化时不生成 SOE，总召仍返回当前品质。
TEST(IEC104LinkManagerTest, SinglePointWireQualityChangeOnlyAppearsInInterrogation) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  LinkManager mgr("IEC104", dir.path() / "config.db");
  mgr.setDataCenterStub(MakeProcessingAwareStub(&state, progress));

  const auto req = MakeServerLinkReq("conn-soe-quality", "0.0.0.0", AllocateFreeTcpPort());
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  IEC104Proto::UpsertPointTableRequest points;
  points.set_conn_name("conn-soe-quality");
  *points.add_points() = MakeBoolPoint("DI-1", 9);
  ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
  ASSERT_TRUE(mgr.StartLink("conn-soe-quality").ok());
  ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));

  const std::vector<uint32_t> flags{0, 0x40, 0x41, 0x20, 0, 0xC0};
  for (const auto bits : flags) {
    auto update = MakeSinglePointUpdate(info.conn_id(), "DI-1", true, 1000);
    update.set_quality_flags(bits);
    update.set_quality(bits == 0 ? DataCenterProto::QUALITY_GOOD
        : (bits & 0x80) != 0 ? DataCenterProto::QUALITY_BAD : DataCenterProto::QUALITY_UNCERTAIN);
    state.DeliverUpdate(update);
  }
  ASSERT_TRUE(progress->WaitForProcessed(flags.size()));
  EXPECT_EQ(QuerySoeTotal(mgr, "conn-soe-quality"), 0);
  const auto snapshot = IEC104LinkManagerTestPeer::BuildInterrogationSnapshot(mgr, "conn-soe-quality");
  ASSERT_EQ(snapshot.size(), 1u);
  EXPECT_TRUE(snapshot.front().boolValue);
  EXPECT_EQ(snapshot.front().quality, 0xC0);
  ASSERT_TRUE(mgr.StopLink("conn-soe-quality").ok());
}

// 验证：真实和模拟变位均发普通遥信，兼容旧点表时追加 SOE，显式关闭时仅发普通遥信。
TEST(IEC104LinkManagerTest, SinglePointChangesFormSoeOnlyForEnabledPoints) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  auto stub = MakeProcessingAwareStub(&state, progress);

  LinkManager mgr("IEC104", dir.path() / "config.db");
  mgr.setDataCenterStub(stub);

  const auto port = AllocateFreeTcpPort();
  auto req = MakeServerLinkReq("conn-soe-change", "127.0.0.1", port);
  req.mutable_config()->set_point_with_time(true);
  req.mutable_config()->set_point_dedupe(true);
  req.mutable_config()->set_point_batch_window_ms(500);
  req.mutable_config()->mutable_apci()->set_k(16);
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  IEC104Proto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-soe-change");
  *ptReq.add_points() = MakeBoolPoint("DI-1", 9);
  auto* disabled = ptReq.add_points();
  *disabled = MakeBoolPoint("DI-2", 10);
  disabled->set_soe_enabled(false);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-soe-change").ok());

  ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));
  SinglePointMaster master;
  ASSERT_NO_FATAL_FAILURE(master.Connect(port));
  ASSERT_NO_FATAL_FAILURE(master.Expect({}));

  constexpr int64_t ts = 1704067200000;
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-2", false, ts));
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-2", true, ts + 1));

  // 开启 SOE 的遥信由合变分，再由分变合，仅两次变位落盘。
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", true, ts));
  auto off = MakeSinglePointUpdate(info.conn_id(), "DI-1", false, ts + 1);
  off.set_quality(DataCenterProto::QUALITY_BAD);
  off.set_quality_flags(0xC1);
  state.DeliverUpdate(off);
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", false, ts + 2));
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", true, ts + 3));
  ASSERT_TRUE(progress->WaitForProcessed(6));
  ASSERT_NO_FATAL_FAILURE(master.Expect({{1, 10, 1}, {1, 9, 0xC0}, {30, 9, 0xC0}, {1, 9, 1}, {30, 9, 1}}));

  IEC104Proto::QuerySoeRequest query;
  query.set_conn_name("conn-soe-change");
  IEC104Proto::QuerySoeResponse response;
  ASSERT_TRUE(mgr.QuerySoe(query, &response).ok());
  EXPECT_EQ(response.total_count(), 2u);
  ASSERT_EQ(response.events_size(), 2);
  EXPECT_EQ(response.events(0).ioa(), 9u);
  EXPECT_TRUE(response.events(0).state());
  EXPECT_EQ(response.events(0).ts_ms(), ts + 3);
  EXPECT_EQ(response.events(0).quality(), 0u);
  EXPECT_EQ(response.events(1).ioa(), 9u);
  EXPECT_FALSE(response.events(1).state());
  EXPECT_EQ(response.events(1).ts_ms(), ts + 1);
  EXPECT_EQ(response.events(1).quality(), 0xC0u);

  const auto snapshot = IEC104LinkManagerTestPeer::BuildInterrogationSnapshot(mgr, "conn-soe-change");
  EXPECT_THAT(snapshot, testing::Contains(testing::AllOf(
      testing::Field(&PointValue::ioa, 10u), testing::Field(&PointValue::boolValue, true))));
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 1u);

  // 从真实合位切到模拟分位，普通报文由快照提供，重复应用不应再产生 SOE。
  IEC104Proto::SetSimulationValuesRequest simulation;
  simulation.set_conn_name("conn-soe-change");
  auto* point = simulation.add_points();
  point->set_tag("DI-1");
  point->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  point->set_bool_value(false);
  IEC104Proto::SimulationSnapshot simulated;
  ASSERT_TRUE(mgr.SetSimulationValues(simulation, &simulated).ok());
  ASSERT_NO_FATAL_FAILURE(master.Expect({}));
  ASSERT_TRUE(mgr.ApplySimulationValues("conn-soe-change").ok());
  ASSERT_TRUE(mgr.ApplySimulationValues("conn-soe-change").ok());
  ASSERT_NO_FATAL_FAILURE(master.Expect({{1, 9, 0}, {30, 9, 0}, {1, 9, 0}}));
  EXPECT_EQ(QuerySoeTotal(mgr, "conn-soe-change"), 3);

  // 清除模拟后的真实合位相对上一次发送的模拟分位发生变位。
  ASSERT_TRUE(mgr.ClearSimulationValues("conn-soe-change").ok());
  state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", true, ts + 4));
  ASSERT_TRUE(progress->WaitForProcessed(7));
  ASSERT_NO_FATAL_FAILURE(master.Expect({{1, 9, 1}, {30, 9, 1}}));

  simulation.mutable_points(0)->set_tag("DI-2");
  ASSERT_TRUE(mgr.SetSimulationValues(simulation, &simulated).ok());
  ASSERT_TRUE(mgr.ApplySimulationValues("conn-soe-change").ok());
  ASSERT_NO_FATAL_FAILURE(master.Expect({{1, 10, 0}}));
  EXPECT_EQ(QuerySoeTotal(mgr, "conn-soe-change"), 4);

  // 周期首次发送变化的快照追加 SOE，后续同值周期只重复普通快照。
  simulation.mutable_points(0)->set_tag("DI-1");
  ASSERT_TRUE(mgr.SetSimulationValues(simulation, &simulated).ok());
  ASSERT_TRUE(IEC104LinkManagerTestPeer::SendDueSimulation(mgr, "conn-soe-change").ok());
  ASSERT_TRUE(IEC104LinkManagerTestPeer::SendDueSimulation(mgr, "conn-soe-change").ok());
  ASSERT_NO_FATAL_FAILURE(master.Expect({{1, 9, 0}, {30, 9, 0}, {1, 9, 0}}));
  EXPECT_EQ(QuerySoeTotal(mgr, "conn-soe-change"), 5);

  ASSERT_TRUE(mgr.StopLink("conn-soe-change").ok());
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 0u);
}

// 验证：固定遥信不随真实源状态和品质变化产生 SOE。
TEST(IEC104LinkManagerTest, FixedSinglePointDoesNotCreateSoeForRealTransitions) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  LinkManager mgr("IEC104", dir.path() / "config.db");
  mgr.setDataCenterStub(MakeProcessingAwareStub(&state, progress));
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeServerLinkReq("fixed-soe", "127.0.0.1", AllocateFreeTcpPort()), &info).ok());
  IEC104Proto::UpsertPointTableRequest request;
  request.set_conn_name("fixed-soe");
  auto* point = request.add_points();
  *point = MakeBoolPoint("DI", 1);
  point->set_fixed_value_enabled(true);
  point->set_fixed_value(0);
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  ASSERT_TRUE(mgr.StartLink("fixed-soe").ok());
  ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id()));
  for (int64_t index = 0; index < 5; ++index) {
    auto update = MakeSinglePointUpdate(info.conn_id(), "DI", index % 2 != 0, 1000 + index);
    update.set_quality(index % 2 != 0 ? DataCenterProto::QUALITY_GOOD : DataCenterProto::QUALITY_BAD);
    state.DeliverUpdate(update);
  }
  ASSERT_TRUE(progress->WaitForProcessed(5));
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 1u);
  EXPECT_EQ(QuerySoeTotal(mgr, "fixed-soe"), 0);
  ASSERT_TRUE(mgr.StopLink("fixed-soe").ok());
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 0u);
}

// 验证：补传默认关闭；重启后仅补传本次开启期间产生且点位仍开启 SOE 的事件。
TEST(IEC104LinkManagerTest, ReplaysOnlyCurrentGenerationAndEnabledPointAfterRestart) {
  ScopedTempDir dir;
  const auto db = dir.path() / "config.db";
  const auto port = AllocateFreeTcpPort();
  const auto tsMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  constexpr char kConnName[] = "soe-replay";
  FakeDataCenterState state;
  auto progress = std::make_shared<SubscriptionProgress>();
  auto stub = MakeProcessingAwareStub(&state, progress);
  {
    LinkManager mgr("IEC104", db);
    mgr.setDataCenterStub(stub);
    auto req = MakeServerLinkReq(kConnName, "127.0.0.1", port);
    IEC104Proto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
    EXPECT_FALSE(info.config().soe_replay_enabled());
    req.set_create_only(false);

    IEC104Proto::UpsertPointTableRequest points;
    points.set_conn_name(kConnName);
    points.set_replace(true);
    *points.add_points() = MakeBoolPoint("DI-1", 9);
    *points.add_points() = MakeBoolPoint("DI-2", 10);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());

    constexpr std::array<bool, 4> replayStates{false, true, false, true};
    for (size_t phase = 0; phase < replayStates.size(); ++phase) {
      SCOPED_TRACE(phase);
      if (phase > 0) {
        req.mutable_config()->set_soe_replay_enabled(replayStates[phase]);
        ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
      }
      ASSERT_TRUE(mgr.StartLink(kConnName).ok());
      ASSERT_TRUE(WaitForSubscriptionCreated(state, info.conn_id(), phase + 1));
      state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-1", false, tsMs));
      auto event = MakeSinglePointUpdate(info.conn_id(), "DI-1", true, tsMs + 1);
      if (phase == 3) {
        event.set_quality(DataCenterProto::QUALITY_BAD);
        event.set_quality_flags(0xC0);
      }
      state.DeliverUpdate(event);
      ASSERT_TRUE(progress->WaitForProcessed(2 * (phase + 1)));
      EXPECT_EQ(QuerySoeTotal(mgr, kConnName), static_cast<int64_t>(phase + 1));
      if (phase == 0) {
        ASSERT_NO_FATAL_FAILURE(ExpectSoeOnActivation(port, false));
      }
      if (phase == 3) {
        state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-2", false, tsMs));
        state.DeliverUpdate(MakeSinglePointUpdate(info.conn_id(), "DI-2", true, tsMs + 1));
        ASSERT_TRUE(progress->WaitForProcessed(10));
      }
      ASSERT_TRUE(mgr.StopLink(kConnName).ok());
    }
    points.mutable_points(1)->set_soe_enabled(false);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
  }

  LinkManager restored("IEC104", db);
  restored.setDataCenterStub(stub);
  IEC104Proto::LinkInfo info;
  ASSERT_TRUE(restored.GetLink(kConnName, &info).ok());
  EXPECT_TRUE(info.config().soe_replay_enabled());
  ASSERT_EQ(info.state(), IEC104Proto::LINK_STATE_RUNNING);
  EXPECT_EQ(QuerySoeTotal(restored, kConnName), 5);
  ASSERT_NO_FATAL_FAILURE(ExpectSoeOnActivation(port, true));
  ASSERT_TRUE(restored.StopLink(kConnName).ok());
}
