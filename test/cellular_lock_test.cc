#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <latch>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "PppSerialLock.hpp"

namespace {
namespace fs = std::filesystem;
using CellularDialer::PppSerialRecoveryLock;

class CellularLockTest : public testing::Test {
protected:
  void SetUp() override {
    auto pattern = (fs::temp_directory_path() / "mskdsp-cellular-lock-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    directory_ = pattern;
    path_ = directory_ / "LCK..ttyUSB2";
  }

  void TearDown() override {
    if (!directory_.empty()) {
      std::error_code error;
      fs::remove_all(directory_, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  void Write(std::string_view content) const {
    std::ofstream file(path_);
    file << content;
    file.close();
    ASSERT_TRUE(file.good());
  }

  std::string Read() const {
    std::ifstream file(path_);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  }

  void WriteStaleLock() const {
    const pid_t child = ::fork();
    if (child == 0) {
      ::_exit(0);
    }
    ASSERT_GT(child, 0);
    pid_t result;
    do {
      result = ::waitpid(child, nullptr, 0);
    } while (result < 0 && errno == EINTR);
    ASSERT_EQ(result, child);
    Write(std::format("{:>10}\n", child));
  }

  // 保留本程序发布的原始 inode 和标记，关闭旧描述符，模拟容器重启后重用 PID。
  void LeaveRecoveryLock() const {
    const auto saved = directory_ / "saved";
    {
      PppSerialRecoveryLock lock;
      ASSERT_TRUE(lock.Acquire(path_));
      fs::rename(path_, saved);
    }
    fs::rename(saved, path_);
  }

  fs::path directory_;
  fs::path path_;
};

// 空闲串口只能被一个恢复操作占有，锁文件使用 pppd 兼容的 ASCII PID 格式。
TEST_F(CellularLockTest, OwnsUntilScopeExit) {
  EXPECT_FALSE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_TRUE(PppSerialRecoveryLock::PrepareForOpen(path_));
  EXPECT_TRUE(fs::is_empty(directory_));
  {
    PppSerialRecoveryLock owner;
    ASSERT_TRUE(owner.Acquire(path_));
    EXPECT_TRUE(owner.IsHeld());
    EXPECT_EQ(Read(), std::format("{:>10}\n", ::getpid()));
    EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
    EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
    PppSerialRecoveryLock contender;
    EXPECT_FALSE(contender.Acquire(path_));
    EXPECT_TRUE(owner.IsHeld());
  }
  EXPECT_TRUE(fs::is_empty(directory_));
}

// 直接打开 AT 口也要移除失效的 pppd 锁，不能等到首条 AT 超时才处理。
TEST_F(CellularLockTest, ClearsStaleLockBeforeOpeningThePort) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  ASSERT_TRUE(PppSerialRecoveryLock::PrepareForOpen(path_));
  EXPECT_TRUE(fs::is_empty(directory_));
}

// 同一 PID 只有本程序标记及已释放的独占锁同时成立时才允许接管，周期检查只读。
TEST_F(CellularLockTest, ReusesMarkedLockAfterThePreviousDescriptorWasClosed) {
  ASSERT_NO_FATAL_FAILURE(LeaveRecoveryLock());
  const auto original = Read();
  if (::setxattr(path_.c_str(), "user.mskdsp-test", "1", 1, XATTR_CREATE) < 0) {
    const int error = errno;
    ASSERT_TRUE(error == EOPNOTSUPP || error == EPERM || error == EACCES) << error;
    EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
    EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
    EXPECT_EQ(Read(), original);
    return;
  }
  EXPECT_FALSE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_EQ(Read(), original);
  ASSERT_TRUE(PppSerialRecoveryLock::PrepareForOpen(path_));
  EXPECT_TRUE(fs::is_empty(directory_));
  ASSERT_NO_FATAL_FAILURE(LeaveRecoveryLock());
  PppSerialRecoveryLock next;
  ASSERT_TRUE(next.Acquire(path_));
  EXPECT_TRUE(next.IsHeld());
}

// 有本程序标记但 PID 正文不再是原格式，或已变为其他活进程，仍按占用处理。
TEST_F(CellularLockTest, RejectsRewrittenRecoveryLock) {
  ASSERT_NO_FATAL_FAILURE(LeaveRecoveryLock());
  for (const auto &text : {std::format("{}\n", ::getpid()), std::format("{:>10}\n", ::getppid())}) {
    Write(text);
    EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
    EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
    PppSerialRecoveryLock next;
    EXPECT_FALSE(next.Acquire(path_));
    EXPECT_EQ(Read(), text);
  }
}

// 隔离后发现锁已被替换应原样还回，若此时公共路径又有新锁则两份都要保留。
TEST_F(CellularLockTest, RestoresOnlyWhenThePublicNameIsStillFree) {
  const auto isolated = directory_ / "isolated";
  for (bool anotherOwner : {false, true}) {
    Write("replacement\n");
    const auto verify = [&](const fs::path &name) {
      if (name == path_) {
        return true;
      }
      if (anotherOwner) {
        Write("new owner\n");
      }
      return false;
    };
    EXPECT_FALSE(CellularDialer::ppp_lock_detail::RemoveChecked(path_, isolated, verify));
    EXPECT_EQ(Read(), anotherOwner ? "new owner\n" : "replacement\n");
    EXPECT_EQ(fs::exists(isolated), anotherOwner);
    if (anotherOwner) {
      std::ifstream saved(isolated);
      std::string content;
      ASSERT_TRUE(std::getline(saved, content));
      EXPECT_EQ(content, "replacement");
    }
  }
}

// 已回收进程遗留的锁不再阻挡逃逸；仅检查占用时仍保留原锁。
TEST_F(CellularLockTest, ReclaimsOnlyAfterOwnerHasExited) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  EXPECT_FALSE(PppSerialRecoveryLock::IsBusy(path_));
  ASSERT_TRUE(fs::exists(path_));
  {
    PppSerialRecoveryLock lock;
    ASSERT_TRUE(lock.Acquire(path_));
    EXPECT_TRUE(lock.IsHeld());
    EXPECT_EQ(Read(), std::format("{:>10}\n", ::getpid()));
  }
  EXPECT_TRUE(fs::is_empty(directory_));
}

// 两个恢复任务同时遇到旧锁，只能有一个接管且失败方不得破坏新锁。
TEST_F(CellularLockTest, OnlyOneContenderCanReclaim) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  {
    PppSerialRecoveryLock first, second;
    std::latch start(1);
    bool acquired = false;
    std::jthread contender([&] {
      start.wait();
      acquired = first.Acquire(path_);
    });
    start.count_down();
    const bool other = second.Acquire(path_);
    contender.join();
    EXPECT_NE(acquired, other);
    EXPECT_EQ(first.IsHeld(), acquired);
    EXPECT_EQ(second.IsHeld(), other);
    EXPECT_EQ(Read(), std::format("{:>10}\n", ::getpid()));
  }
  EXPECT_TRUE(fs::is_empty(directory_));
}

// 预检后锁被活进程替换，或原 PID 已被复用时，取锁时必须重新核验。
TEST_F(CellularLockTest, ProtectsLiveOwnerAfterPreflight) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  ASSERT_FALSE(PppSerialRecoveryLock::IsBusy(path_));
  const auto live = std::format("{:>10}\n", ::getpid());
  fs::remove(path_);
  Write(live);
  PppSerialRecoveryLock lock;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
  EXPECT_FALSE(lock.Acquire(path_));
  EXPECT_EQ(Read(), live);
}

// 持有期间出现相同 PID 的新文件，不能继续发送或在析构时删掉新文件。
TEST_F(CellularLockTest, PreservesReplacementEvenWhenPidMatches) {
  {
    PppSerialRecoveryLock lock;
    ASSERT_TRUE(lock.Acquire(path_));
    fs::remove(path_);
    Write(std::format("{:>10}\n", ::getpid()));
    EXPECT_FALSE(lock.IsHeld());
  }
  EXPECT_EQ(Read(), std::format("{:>10}\n", ::getpid()));
}

// 同一 inode 的内容被其他程序改写后，即使仍能读出相同 PID，恢复方也失去所有权。
TEST_F(CellularLockTest, PreservesChangedOwnerInSameFile) {
  for (const auto &text : {std::string("unknown\n"), std::format("{}\n", ::getpid())}) {
    {
      PppSerialRecoveryLock lock;
      ASSERT_TRUE(lock.Acquire(path_));
      Write(text);
      EXPECT_FALSE(lock.IsHeld());
    }
    EXPECT_EQ(Read(), text);
    fs::remove(path_);
  }
}

// 空锁、无效 PID、溢出及夹带多余内容均按占用处理，不能只解析数字前缀。
TEST_F(CellularLockTest, ProtectsUnknownOwners) {
  for (const auto *text : {"", "0\n", "-1\n", "9999999999\n", "12345", "23 extra\n", "1234567\n1\n", "abc"}) {
    SCOPED_TRACE(text);
    Write(text);
    PppSerialRecoveryLock lock;
    EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
    EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
    EXPECT_FALSE(lock.Acquire(path_));
    EXPECT_EQ(Read(), text);
  }
}

// 符号链接、存在其他硬链接的文件、不可读取的锁及管道都不作为遗留锁接管。
TEST_F(CellularLockTest, RejectsUnsafeFilesWithoutFollowingSymlinks) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  const auto target = directory_ / "target";
  fs::rename(path_, target);
  fs::create_symlink(target, path_);
  PppSerialRecoveryLock first;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(first.Acquire(path_));
  EXPECT_TRUE(fs::is_symlink(path_));
  fs::remove(path_);
  fs::create_hard_link(target, path_);
  PppSerialRecoveryLock linked;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(linked.Acquire(path_));
  EXPECT_TRUE(fs::equivalent(target, path_));
  fs::remove(path_);
  fs::rename(target, path_);
  ASSERT_EQ(::chmod(path_.c_str(), 0000), 0);
  PppSerialRecoveryLock second;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(second.Acquire(path_));
  EXPECT_TRUE(fs::exists(path_));
  fs::remove(path_);
  ASSERT_EQ(::mkfifo(path_.c_str(), 0600), 0);
  PppSerialRecoveryLock third;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(third.Acquire(path_));
  EXPECT_TRUE(fs::is_fifo(path_));
}

// 即使 PID 已失效，也要避让已经在处理该锁的竞争方。
TEST_F(CellularLockTest, DoesNotCompeteForLockedStaleFile) {
  ASSERT_NO_FATAL_FAILURE(WriteStaleLock());
  const auto original = Read();
  const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(::flock(fd, LOCK_EX | LOCK_NB), 0);
  PppSerialRecoveryLock lock;
  EXPECT_TRUE(PppSerialRecoveryLock::IsBusy(path_));
  EXPECT_FALSE(PppSerialRecoveryLock::PrepareForOpen(path_));
  EXPECT_FALSE(lock.Acquire(path_));
  EXPECT_EQ(Read(), original);
  ::close(fd);
}
}  // namespace
