#pragma once

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string_view>

#include "Logger.h"

namespace CellularDialer {
namespace ppp_lock_detail {

using Path = std::filesystem::path;

inline bool MoveWithoutReplacing(const Path &from, const Path &to) {
  if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
    return true;
  }
  const int error = errno;
  LOG_WARNING("无法以不覆盖方式移动 PPP 串口锁，原路径={}，目标路径={}，系统错误码={}", from.string(), to.string(), error);
  return false;
}

// 只在私有目录中删除核验过的文件。回滚也不允许覆盖后来者的锁。
template <typename Verify>
bool RemoveChecked(const Path &path, const Path &isolated, const Verify &verify) {
  if (!verify(path) || !MoveWithoutReplacing(path, isolated)) {
    return false;
  }
  if (verify(isolated)) {
    if (::unlink(isolated.c_str()) == 0) {
      return true;
    }
    const int error = errno;
    LOG_WARNING("无法删除已隔离的 PPP 串口锁，路径={}，系统错误码={}", isolated.string(), error);
  } else {
    LOG_WARNING("PPP 串口锁归属已变化，放弃清理，路径={}", path.string());
  }
  if (!MoveWithoutReplacing(isolated, path)) {
    LOG_WARNING("无法还原原锁，保留冲突文件 {}", isolated.string());
  }
  return false;
}

}  // namespace ppp_lock_detail

// 与 pppd 共用 LCK..设备名。标记放在扩展属性中，保留传统 ASCII PID 文件格式。
class PppSerialRecoveryLock {
  using Path = std::filesystem::path;
  static constexpr char kMarker[] = "user.mskdsp.ppp-recovery-v1";

public:
  PppSerialRecoveryLock() = default;
  PppSerialRecoveryLock(const PppSerialRecoveryLock &) = delete;
  PppSerialRecoveryLock &operator=(const PppSerialRecoveryLock &) = delete;

  ~PppSerialRecoveryLock() {
    if (fd_ >= 0) {
      ppp_lock_detail::RemoveChecked(path_, directory_ / "released", [this](const Path &name) { return OwnedAt(name); });
      if (SameFile(fd_, staged_)) {
        ::unlink(staged_.c_str());
      }
      ::close(fd_);
    }
    if (!directory_.empty() && ::rmdir(directory_.c_str()) < 0) {
      LOG_WARNING("PPP 锁恢复时发生竞争或清理失败，保留目录 {}", directory_.string());
    }
  }

  static bool IsBusy(const Path &path) {
    const Existing previous(path);
    return !previous.missing && !previous.StaleAt(path);
  }

  static bool PrepareForOpen(const Path &path) {
    PppSerialRecoveryLock cleanup;
    return cleanup.ClearPrevious(path);
  }

  bool Acquire(const Path &path) {
    if (!directory_.empty() || !CreateDirectory(path)) {
      return false;
    }
    path_ = path;
    staged_ = directory_ / "candidate";
    fd_ = ::open(staged_.c_str(), O_CREAT | O_EXCL | O_CLOEXEC | O_RDWR, 0600);
    const auto pid = std::format("{:>10}\n", ::getpid());
    if (fd_ < 0 || ::flock(fd_, LOCK_EX | LOCK_NB) != 0 ||
        ::write(fd_, pid.data(), pid.size()) != static_cast<ssize_t>(pid.size()) || !OwnedAt(staged_)) {
      return false;
    }
    if (::fsetxattr(fd_, kMarker, pid.data(), pid.size(), XATTR_CREATE) < 0) {
      const int error = errno;
      LOG_WARNING("无法标记 PPP 恢复锁，重启后将保守避让同 PID 锁，路径={}，系统错误码={}", path.string(), error);
    }
    return ClearPrevious(path) && ppp_lock_detail::MoveWithoutReplacing(staged_, path) && IsHeld();
  }

  bool IsHeld() const { return fd_ >= 0 && OwnedAt(path_); }

private:
  bool CreateDirectory(const Path &path) {
    auto pattern = (path.parent_path() / "mskdsp-ppp.XXXXXX").string();
    if (!::mkdtemp(pattern.data())) {
      const int error = errno;
      LOG_WARNING("无法创建 PPP 串口锁临时目录，路径={}，系统错误码={}", path.string(), error);
      return false;
    }
    directory_ = pattern;
    return true;
  }

  static bool SameFile(int fd, const Path &path) {
    struct stat opened{}, named{};
    return ::fstat(fd, &opened) == 0 && ::lstat(path.c_str(), &named) == 0 &&
           opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
  }

  static pid_t ReadOwner(int fd, bool requireOwnMarker = false) {
    // pppd 的传统锁是右对齐的十进制 PID 加换行。拒绝截断、额外字段和二进制内容。
    std::array<char, 11> bytes{};
    struct stat info{};
    if (::fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1 ||
        (info.st_mode & 0444) == 0 || info.st_size < 2 || info.st_size > static_cast<off_t>(bytes.size()) ||
        ::pread(fd, bytes.data(), bytes.size(), 0) != info.st_size || bytes[info.st_size - 1] != '\n') {
      return 0;
    }
    if (requireOwnMarker) {
      std::array<char, 11> marker{};
      if (info.st_uid != ::geteuid() || (info.st_mode & 0022) != 0 || info.st_size != static_cast<off_t>(bytes.size()) ||
          ::fgetxattr(fd, kMarker, marker.data(), marker.size()) != info.st_size || marker != bytes) {
        return 0;
      }
    }
    const std::string_view field(bytes.data(), static_cast<size_t>(info.st_size - 1));
    const auto first = field.find_first_not_of(' ');
    if (first == field.npos) {
      return 0;
    }
    pid_t owner{};
    const auto end = field.data() + field.size();
    const auto parsed = std::from_chars(field.data() + first, end, owner);
    if (parsed.ec != std::errc{} || parsed.ptr != end || owner <= 0) {
      return 0;
    }
    // 本程序只写入固定宽度、空格补齐的 PID。其他写法不能被确认为自己的锁。
    if (owner == ::getpid() && (field.size() != 10 || field[first] == '0')) {
      return 0;
    }
    return owner;
  }

  bool OwnedAt(const Path &path) const {
    return ReadOwner(fd_) == ::getpid() && SameFile(fd_, path);
  }

  struct Existing {
    explicit Existing(const Path &path) {
      struct stat before{};
      if (::lstat(path.c_str(), &before) < 0) {
        missing = errno == ENOENT;
        return;
      }
      if (!S_ISREG(before.st_mode)) {
        return;
      }
      fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK);
      struct stat opened{};
      if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0 && ::fstat(fd, &opened) == 0 &&
          before.st_dev == opened.st_dev && before.st_ino == opened.st_ino) {
        owner = ReadOwner(fd);
      }
    }

    Existing(const Existing &) = delete;
    Existing &operator=(const Existing &) = delete;

    ~Existing() {
      if (fd >= 0) {
        ::close(fd);
      }
    }

    bool StaleAt(const Path &path) const {
      // 容器重启后本程序可能再次为 PID 1。旧描述符已释放才可能在构造时取得独占 flock。
      const bool samePid = owner == ::getpid();
      return owner > 0 && ReadOwner(fd, samePid) == owner && SameFile(fd, path) &&
             (samePid || (::kill(owner, 0) < 0 && errno == ESRCH));
    }

    int fd{-1};
    pid_t owner{};
    bool missing{};
  };

  bool ClearPrevious(const Path &path) {
    const Existing previous(path);
    if (previous.missing) {
      return true;
    }
    if (!previous.StaleAt(path) || (directory_.empty() && !CreateDirectory(path))) {
      return false;
    }
    if (!ppp_lock_detail::RemoveChecked(path, directory_ / "previous", [&](const Path &name) { return previous.StaleAt(name); })) {
      return false;
    }
    LOG_INFO("已回收 PPP 遗留串口锁，路径={}，原进程={}", path.string(), previous.owner);
    struct stat current{};
    return ::lstat(path.c_str(), &current) < 0 && errno == ENOENT;
  }

  int fd_{-1};
  Path path_, directory_, staged_;
};

}  // namespace CellularDialer
