#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace ModbusRTU {

// 测试端读写主端，待测串口通过从端路径收发真实 RTU 帧。
class ScopedPseudoTty {
public:
  ScopedPseudoTty() {
    masterFd_ = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (masterFd_ < 0) {
      error_ = std::string("打开 PTY 主端失败: ") + std::strerror(errno);
      return;
    }
    if (::grantpt(masterFd_) != 0) {
      error_ = std::string("授权 PTY 从端失败: ") + std::strerror(errno);
      closeAll();
      return;
    }
    if (::unlockpt(masterFd_) != 0) {
      error_ = std::string("解锁 PTY 从端失败: ") + std::strerror(errno);
      closeAll();
      return;
    }

    char slaveName[128] = {};
    if (::ptsname_r(masterFd_, slaveName, sizeof(slaveName)) != 0) {
      error_ = std::string("获取 PTY 从端路径失败: ") + std::strerror(errno);
      closeAll();
      return;
    }
    slavePath_ = slaveName;

    slaveFd_ = ::open(slavePath_.c_str(), O_RDWR | O_NOCTTY);
    if (slaveFd_ < 0) {
      error_ = std::string("打开 PTY 从端失败: ") + std::strerror(errno);
      closeAll();
      return;
    }
  }

  ScopedPseudoTty(const ScopedPseudoTty&) = delete;
  ScopedPseudoTty& operator=(const ScopedPseudoTty&) = delete;
  ~ScopedPseudoTty() { closeAll(); }

  bool ok() const { return masterFd_ >= 0 && slaveFd_ >= 0; }
  const std::string& error() const { return error_; }
  const std::string& slavePath() const { return slavePath_; }

  bool readExact(std::vector<uint8_t>* out, size_t size, int timeoutMs) const {
    if (out == nullptr || masterFd_ < 0) {
      return false;
    }
    out->clear();
    out->reserve(size);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out->size() < size) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0) {
        return false;
      }
      pollfd fd{.fd = masterFd_, .events = POLLIN, .revents = 0};
      if (::poll(&fd, 1, static_cast<int>(remaining.count())) <= 0) {
        return false;
      }
      uint8_t buffer[64] = {};
      const auto toRead = std::min(size - out->size(), sizeof(buffer));
      const auto count = ::read(masterFd_, buffer, toRead);
      if (count <= 0) {
        return false;
      }
      out->insert(out->end(), buffer, buffer + count);
    }
    return true;
  }

  bool writeAll(const std::vector<uint8_t>& data) const {
    size_t offset = 0;
    while (offset < data.size()) {
      const auto count = ::write(masterFd_, data.data() + offset, data.size() - offset);
      if (count <= 0) {
        return false;
      }
      offset += static_cast<size_t>(count);
    }
    return true;
  }

private:
  void closeAll() {
    if (slaveFd_ >= 0) {
      ::close(slaveFd_);
      slaveFd_ = -1;
    }
    if (masterFd_ >= 0) {
      ::close(masterFd_);
      masterFd_ = -1;
    }
  }

  int masterFd_ = -1;
  int slaveFd_ = -1;
  std::string slavePath_;
  std::string error_;
};

}  // namespace ModbusRTU
