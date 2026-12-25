#include "VerticalMaintenance.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <string>
#include <utility>

#include "Logger.h"
#include "ThreadUtil.hpp"

namespace mskdsp::platformagent {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto kProtection = 30s;

struct Descriptor {
  explicit Descriptor(int value) : fd(value) {}
  Descriptor(const Descriptor &) = delete;
  Descriptor &operator=(const Descriptor &) = delete;
  ~Descriptor() {
    if (fd >= 0) ::close(fd);
  }
  const int fd;
};

constexpr const char *kDirect = ".vertical-maintenance.direct";
constexpr const char *kIntent = ".vertical-maintenance.intent";
constexpr const char *kDevice = ".vertical-maintenance.lock";
constexpr off_t kMarkerLength = 57;

bool NoAcl(int fd, const char *attribute) {
  return ::fgetxattr(fd, attribute, nullptr, 0) < 0 && (errno == ENODATA || errno == ENOTSUP);
}

bool Trusted(const struct stat &info, bool marker) {
  return S_ISREG(info.st_mode) && info.st_uid == ::geteuid() && info.st_nlink == 1 &&
         (info.st_mode & 07777) == 0600 && (info.st_size == 0 || (marker && info.st_size == kMarkerLength));
}

bool Matches(int directory, int fd, const char *name, bool marker = false) {
  struct stat opened {}, current {};
  return fd >= 0 && ::fstat(fd, &opened) == 0 && Trusted(opened, marker) &&
         NoAcl(fd, "system.posix_acl_access") && ::fstatat(directory, name, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
         Trusted(current, marker) && current.st_dev == opened.st_dev && current.st_ino == opened.st_ino;
}

int OpenFile(int directory, const char *name, bool marker = false) {
  const auto flags = (marker ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
  // 后台和多个前台可能同时首次创建。只接受预先检查过的普通文件或自己独占创建的文件。
  for (int attempt = 0; attempt < 2; ++attempt) {
    struct stat before {};
    if (::fstatat(directory, name, &before, AT_SYMLINK_NOFOLLOW) == 0) {
      if (!Trusted(before, marker)) return -1;
      const int fd = ::openat(directory, name, flags);
      struct stat opened {};
      if (fd < 0) return -1;
      if (::fstat(fd, &opened) == 0 && before.st_dev == opened.st_dev && before.st_ino == opened.st_ino) return fd;
      ::close(fd);
      return -1;
    }
    if (errno != ENOENT) return -1;
    const int fd = ::openat(directory, name, flags | O_CREAT | O_EXCL, 0600);
    if (fd >= 0 || errno != EEXIST) return fd;
  }
  return -1;
}

bool RecordDeadline(int directory) {
  std::string boot;
  if (!(std::ifstream("/proc/sys/kernel/random/boot_id") >> boot) || boot.size() != 36 ||
      boot.find_first_not_of("0123456789abcdef-") != std::string::npos) return false;
  const Descriptor file(OpenFile(directory, kDirect, true));
  if (!Matches(directory, file.fd, kDirect, true)) return false;
  struct timespec now {};
  if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0) return false;
  const auto until = (now.tv_sec + kProtection.count()) * 1000000000LL + now.tv_nsec;
  char record[kMarkerLength + 1]{};
  // 只跨应用重启，不要求跨掉电持久化。持装置共享锁写完才可通知上位机。
  return std::snprintf(record, sizeof(record), "%s %020lld", boot.c_str(), until) == kMarkerLength &&
         ::pwrite(file.fd, record, kMarkerLength, 0) == kMarkerLength &&
         Matches(directory, file.fd, kDirect, true);
}

bool TryShare(int fd, Clock::time_point deadline, const VerticalMaintenanceService::Cancelled &cancelled) {
  while (!cancelled()) {
    if (::flock(fd, LOCK_SH | LOCK_NB) == 0) return true;
    if ((errno != EWOULDBLOCK && errno != EINTR) || Clock::now() >= deadline) break;
    std::this_thread::sleep_until(std::min(deadline, Clock::now() + 20ms));
  }
  return false;
}

bool ParseNumber(std::string_view text, unsigned &number) {
  if (text.empty() || (text.size() > 1 && text.front() == '0')) return false;
  const auto *end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, number);
  return result.ec == std::errc{} && result.ptr == end;
}
}  // namespace

struct VerticalHold {
  explicit VerticalHold(int directory)
      : intent(OpenFile(directory, kIntent)), device(OpenFile(directory, kDevice)) {}
  // 析构逆序释放，装置锁先于意向锁。
  Descriptor intent;
  Descriptor device;
};

VerticalMaintenanceService::VerticalMaintenanceService(std::filesystem::path directory)
    : directory_(std::move(directory)),
      expiry_(ModuleManager::StartModuleThread("PlatformAgent", [this](std::stop_token stop) { Expire(stop); })) {}

bool VerticalMaintenanceService::IsMaintenancePeer(std::string_view peer) {
  // 仅处理 gRPC 提供的实际对端，不采信请求元数据。平台普通隧道的环回连接不能占用维护口。
  constexpr std::string_view prefix = "ipv4:11.22.33.";
  if (!peer.starts_with(prefix)) return false;
  peer.remove_prefix(prefix.size());
  const auto split = peer.find(':');
  unsigned host = 0, port = 0;
  return split != std::string_view::npos && ParseNumber(peer.substr(0, split), host) && host >= 3 &&
         host <= 254 && host != 44 && ParseNumber(peer.substr(split + 1), port) && port > 0 && port <= 65535;
}

VerticalMaintenanceService::Hold VerticalMaintenanceService::Acquire(const Cancelled &cancelled,
                                                                     std::chrono::milliseconds wait) {
  bool busy{};
  return AcquireFor(cancelled, wait, false, busy);
}

VerticalMaintenanceService::Hold VerticalMaintenanceService::AcquireFor(const Cancelled &cancelled,
                                                                        std::chrono::milliseconds wait,
                                                                        bool direct, bool &busy) {
  if (cancelled()) return {};
  if (!waiting_.try_acquire()) {
    busy = true;
    return {};
  }
  struct Waiting {
    std::counting_semaphore<8> &slots;
    ~Waiting() { slots.release(); }
  } waiting{waiting_};
  const auto deadline = Clock::now() + wait;
  const Descriptor directory(::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct stat info {};
  if (directory.fd < 0 || ::fstat(directory.fd, &info) != 0 || info.st_uid != ::geteuid() || (info.st_mode & 0022) ||
      !NoAcl(directory.fd, "system.posix_acl_access") || !NoAcl(directory.fd, "system.posix_acl_default")) {
    LOG_WARNING("纵密维护保护目录异常，未连接装置");
    return {};
  }
  auto hold = std::make_shared<VerticalHold>(directory.fd);
  if (!Matches(directory.fd, hold->intent.fd, kIntent) || !Matches(directory.fd, hold->device.fd, kDevice)) {
    LOG_WARNING("纵密维护锁文件检查失败，未连接装置");
    return {};
  }
  // 不等待配置数据库、备份目录锁或平台会话锁。先发出意向，再等后台关闭在途连接。
  if (!TryShare(hold->intent.fd, deadline, cancelled) || !TryShare(hold->device.fd, deadline, cancelled) ||
      cancelled()) {
    busy = Clock::now() >= deadline;
    LOG_INFO("纵密维护保护等待取消或超时，未连接装置");
    return {};
  }
  if (!Matches(directory.fd, hold->intent.fd, kIntent) || !Matches(directory.fd, hold->device.fd, kDevice)) {
    LOG_WARNING("纵密维护锁文件已变化，未连接装置");
    return {};
  }
  if (direct) {
    std::lock_guard lock(direct_);
    if (cancelled() || !RecordDeadline(directory.fd)) {
      LOG_WARNING("未记录本次纵密直连维护保护，未连接装置");
      return {};
    }
  }
  return hold;
}

void VerticalMaintenanceService::KeepFor(Hold hold, std::chrono::milliseconds duration) {
  if (!hold) return;
  const auto deadline = Clock::now() + duration;
  {
    std::lock_guard lock(mutex_);
    // 各连接独立持锁。短暂的远程切换不能缩短另一台电脑的直连保护。
    if (deadline <= expires_) return;
    if (!tail_) LOG_INFO("已保护纵密前台维护，后台暂缓读取装置");
    tail_ = std::move(hold);
    expires_ = deadline;
  }
  changed_.notify_one();
}

void VerticalMaintenanceService::Expire(std::stop_token stop) {
  std::unique_lock lock(mutex_);
  while (!stop.stop_requested()) {
    if (!tail_) {
      changed_.wait(lock, stop, [this] { return static_cast<bool>(tail_); });
      continue;
    }
    const auto deadline = expires_;
    changed_.wait_until(lock, stop, deadline, [this, deadline] { return deadline != expires_; });
    if (Clock::now() >= expires_) {
      tail_.reset();
      LOG_INFO("纵密维护保护期结束，下一轮采集将重新检查维护状态");
    }
  }
}

grpc::Status VerticalMaintenanceService::Protect(grpc::ServerContext *context,
                                                   const maintenance::v1::ProtectRequest *,
                                                   maintenance::v1::ProtectReply *reply) {
  return ProtectPeer(context->peer(), [context] { return context->IsCancelled(); }, reply);
}

grpc::Status VerticalMaintenanceService::ProtectPeer(std::string_view peer, const Cancelled &cancelled,
                                                       maintenance::v1::ProtectReply *reply,
                                                       std::chrono::milliseconds wait) {
  if (!IsMaintenancePeer(peer))
    return {grpc::StatusCode::PERMISSION_DENIED, "仅允许通过现场维护网口申请纵密保护"};
  bool busy{};
  auto hold = AcquireFor(cancelled, wait, true, busy);
  if (cancelled()) return {grpc::StatusCode::CANCELLED, "纵密维护申请已取消"};
  if (busy) return {grpc::StatusCode::RESOURCE_EXHAUSTED, "纵密采集尚未退出，请稍后重试"};
  if (!hold) return {grpc::StatusCode::UNAVAILABLE, "未确认后台采集已让行，请稍后重试"};
  KeepFor(std::move(hold), kProtection);
  reply->set_hold_seconds(kProtection.count());
  return grpc::Status::OK;
}

std::shared_ptr<VerticalMaintenanceService> LocalVerticalMaintenance() {
  static const auto service = std::make_shared<VerticalMaintenanceService>("./conf");
  return service;
}
}  // namespace mskdsp::platformagent
