#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "VerticalMaintenance.h"

namespace {
using namespace std::chrono_literals;
namespace pa = mskdsp::platformagent;
namespace wire = mskdsp::maintenance::v1;
namespace fs = std::filesystem;

class VerticalMaintenanceTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto pattern = (fs::current_path() / "vertical-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root = pattern;
    service = std::make_unique<pa::VerticalMaintenanceService>(root);
    intent = Open(".vertical-maintenance.intent");
    device = Open(".vertical-maintenance.lock");
    ASSERT_GE(intent, 0);
    ASSERT_GE(device, 0);
  }
  void TearDown() override {
    service.reset();
    if (device >= 0) ::close(device);
    if (intent >= 0) ::close(intent);
    if (!root.empty()) fs::remove_all(root);
  }
  int Open(const char *name) const {
    return ::open((root / name).c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  }
  static bool Available(int fd) {
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) return false;
    EXPECT_EQ(::flock(fd, LOCK_UN), 0);
    return true;
  }
  template <class Predicate>
  static bool WaitFor(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      if (ready()) return true;
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }
  fs::path root;
  std::unique_ptr<pa::VerticalMaintenanceService> service;
  int intent = -1;
  int device = -1;
};

// 只接受 101 口现场电脑，不给平台环回转发、广播地址或纵密端点发放占用。
TEST(VerticalMaintenancePeer, AcceptsOnlyMaintenanceComputers) {
  using Service = pa::VerticalMaintenanceService;
  EXPECT_TRUE(Service::IsMaintenancePeer("ipv4:11.22.33.41:22001"));
  EXPECT_TRUE(Service::IsMaintenancePeer("ipv4:11.22.33.254:65300"));
  for (const char *peer : {"ipv4:11.22.33.0:1", "ipv4:11.22.33.1:22", "ipv4:11.22.33.2:300",
                           "ipv4:11.22.33.44:8888", "ipv4:11.22.33.255:10", "ipv4:11.22.33.1234:1",
                           "ipv4:11.22.33.41", "ipv4:11.22.33.4:x", "ipv4:127.0.0.1:4000",
                           "ipv4:192.168.1.3:4000", "ipv6:[::1]:1", "unix:/tmp/test"}) {
    EXPECT_FALSE(Service::IsMaintenancePeer(peer)) << peer;
  }
}

// 后台正读取时先声明意向，不抢占在途认证，等其关闭连接才确认。
TEST_F(VerticalMaintenanceTest, AnnouncesIntentAndWaitsForCollectorToRelease) {
  ASSERT_EQ(::flock(device, LOCK_EX | LOCK_NB), 0);
  auto opening = std::async(std::launch::async, [&] { return service->Acquire([] { return false; }); });
  ASSERT_TRUE(WaitFor([&] { return !Available(intent); }));
  EXPECT_EQ(opening.wait_for(0ms), std::future_status::timeout);
  ASSERT_EQ(::flock(device, LOCK_UN), 0);
  auto active = opening.get();
  ASSERT_TRUE(active);
  EXPECT_FALSE(Available(device));
  EXPECT_FALSE(Available(intent));
  active.reset();
  EXPECT_TRUE(Available(device));
  EXPECT_TRUE(Available(intent));
}

// 取消和超时均释放意向，不解除后台持有的锁，也不永久停止未来采集。
TEST_F(VerticalMaintenanceTest, CancellationAndTimeoutWithdrawIntent) {
  ASSERT_EQ(::flock(device, LOCK_EX | LOCK_NB), 0);
  std::atomic_bool cancelled{};
  auto opening = std::async(std::launch::async, [&] { return service->Acquire([&] { return cancelled.load(); }); });
  ASSERT_TRUE(WaitFor([&] { return !Available(intent); }));
  cancelled = true;
  EXPECT_EQ(opening.wait_for(2s), std::future_status::ready);
  EXPECT_FALSE(opening.get());
  EXPECT_TRUE(Available(intent));
  EXPECT_FALSE(service->Acquire([] { return false; }, 25ms));
  EXPECT_TRUE(Available(intent));
  ASSERT_EQ(::flock(device, LOCK_UN), 0);
  EXPECT_TRUE(service->Acquire([] { return false; }));
}

// 直连续期、远程多连接及切换角色的短暂间隙不能相互解除，最后一位退出后自动解锁。
TEST_F(VerticalMaintenanceTest, OverlappingHoldsExpireOnlyAfterLastOwner) {
  auto direct = service->Acquire([] { return false; });
  auto remote = service->Acquire([] { return false; });
  auto other = service->Acquire([] { return false; });
  ASSERT_TRUE(direct && remote && other);
  service->KeepFor(std::move(direct), 150ms);
  service->KeepFor(std::move(remote), 10ms);
  other.reset();
  std::this_thread::sleep_for(30ms);
  EXPECT_FALSE(Available(device));
  auto renewed = service->Acquire([] { return false; });
  ASSERT_TRUE(renewed);
  service->KeepFor(std::move(renewed), 180ms);
  EXPECT_FALSE(Available(intent));
  ASSERT_TRUE(WaitFor([&] { return Available(device) && Available(intent); }));
  auto stillOpen = service->Acquire([] { return false; });
  ASSERT_TRUE(stillOpen);
  service->KeepFor(service->Acquire([] { return false; }), 25ms);
  std::this_thread::sleep_for(50ms);
  EXPECT_FALSE(Available(device));
  stillOpen.reset();
  EXPECT_TRUE(WaitFor([&] { return Available(device) && Available(intent); }));
}

// 下位机进程退出不会留下依赖人工清理的暂停文件，空锁文件本身不代表占用。
TEST_F(VerticalMaintenanceTest, ShutdownReleasesLongProtection) {
  service->KeepFor(service->Acquire([] { return false; }), 30s);
  EXPECT_FALSE(fs::exists(root / ".vertical-maintenance.direct"));
  EXPECT_FALSE(Available(device));
  service.reset();
  EXPECT_TRUE(Available(device));
  EXPECT_TRUE(Available(intent));
}

// 直连仍由宿主机转发。进程退出后要保留当前启动周期内刚确认过的截止时间。
TEST_F(VerticalMaintenanceTest, DirectProtectionSurvivesApplicationRestartAndSeparatesBusyFromFailure) {
  const auto marker = root / ".vertical-maintenance.direct";
  constexpr auto peer = "ipv4:11.22.33.41:22001";
  wire::ProtectReply reply;
  auto protect = [&] { return service->ProtectPeer(peer, [] { return false; }, &reply, 25ms); };
  ASSERT_EQ(::flock(device, LOCK_EX | LOCK_NB), 0);
  EXPECT_EQ(protect().error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);
  EXPECT_EQ(reply.hold_seconds(), 0u);
  EXPECT_FALSE(fs::exists(marker));
  ASSERT_EQ(::flock(device, LOCK_UN), 0);
  ASSERT_TRUE(protect().ok());
  EXPECT_EQ(reply.hold_seconds(), 30u);
  EXPECT_FALSE(Available(device));
  std::string boot;
  ASSERT_TRUE(std::ifstream("/proc/sys/kernel/random/boot_id") >> boot);
  auto deadline = [&] {
    std::string id;
    std::uint64_t until{};
    std::ifstream(marker) >> id >> until;
    EXPECT_EQ(id, boot);
    EXPECT_EQ(fs::file_size(marker), 57u);
    return until;
  };
  const auto last = deadline();
  EXPECT_GT(last, 0u);
  ASSERT_TRUE(protect().ok());
  service.reset();
  EXPECT_TRUE(Available(device));
  EXPECT_GE(deadline(), last);
  service = std::make_unique<pa::VerticalMaintenanceService>(root);
  ASSERT_EQ(::chmod(marker.c_str(), 0644), 0);
  reply.Clear();
  EXPECT_EQ(protect().error_code(), grpc::StatusCode::UNAVAILABLE);
  EXPECT_EQ(reply.hold_seconds(), 0u);
  EXPECT_TRUE(Available(device));
  EXPECT_TRUE(Available(intent));
}

// 危险路径不能被改权限、截断或误当成已成功的维护占用。
TEST_F(VerticalMaintenanceTest, UnsafeOrLinkedLockFailsClosed) {
  const auto path = root / ".vertical-maintenance.lock";
  ASSERT_EQ(::chmod(path.c_str(), 0644), 0);
  EXPECT_FALSE(service->Acquire([] { return false; }));
  ASSERT_EQ(::chmod(path.c_str(), 0600), 0);
  fs::create_hard_link(path, root / "alias");
  EXPECT_FALSE(service->Acquire([] { return false; }));
  fs::remove(path);
  std::ofstream(root / "target") << "unchanged";
  fs::create_symlink("target", path);
  EXPECT_FALSE(service->Acquire([] { return false; }));
  EXPECT_EQ(fs::file_size(root / "target"), 9u);
  EXPECT_TRUE(Available(intent));
}

// 服务经真实 gRPC 拒绝环回来源，不能经平台的普通模块隧道暂停装置采集。
TEST_F(VerticalMaintenanceTest, LoopbackCannotPauseCollection) {
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(service.get());
  auto server = builder.BuildAndStart();
  ASSERT_TRUE(server);
  auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
  auto client = wire::VerticalMaintenance::NewStub(channel);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 5s);
  wire::ProtectRequest request;
  wire::ProtectReply response;
  EXPECT_EQ(client->Protect(&context, request, &response).error_code(), grpc::StatusCode::PERMISSION_DENIED);
  EXPECT_EQ(response.hold_seconds(), 0u);
  EXPECT_TRUE(Available(device));
  EXPECT_TRUE(Available(intent));
  server->Shutdown();
}
}  // namespace
