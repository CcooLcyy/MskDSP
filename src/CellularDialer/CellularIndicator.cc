#include "CellularIndicator.hpp"

#include <cerrno>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>
#include <utility>

#include "Logger.h"

namespace CellularDialer {

CellularIndicator::CellularIndicator(std::filesystem::path gpioPath) : gpioPath_(std::move(gpioPath)) {}

void CellularIndicator::Show(State state) {
  if (lastState_ == state) {
    return;
  }

  // 沿用本机 CH9434 指示灯驱动对应的命令。
  std::string_view command;
  switch (state) {
    case State::Off:
      command = "out 14 1\n";
      break;
    case State::WaitingForIpv4:
      command = "out 14 0\n";
      break;
    case State::Ipv4Ready:
      command = "out 15 0\n";
      break;
    default:
      return;
  }

  const int fd = ::open(gpioPath_.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    if (error == ENOENT) {
      LOG_DEBUG("未发现板载蜂窝指示灯接口");
    } else {
      LOG_WARNING("打开板载蜂窝指示灯接口失败，系统错误码={}", error);
    }
    return;
  }

  ssize_t written;
  do {
    written = ::write(fd, command.data(), command.size());
  } while (written < 0 && errno == EINTR);
  const int error = written < 0 ? errno : EIO;
  ::close(fd);
  if (written != static_cast<ssize_t>(command.size())) {
    LOG_WARNING("更新板载蜂窝指示灯失败，系统错误码={}", error);
    return;
  }

  lastState_ = state;
  command.remove_suffix(1);
  LOG_INFO("板载蜂窝指示灯已更新，GPIO 指令={}", command);
}

}  // namespace CellularDialer
