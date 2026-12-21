#include "CellularTransport.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/tty.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <utility>

#include "CellularSim.hpp"
#include "Logger.h"
#include "PppSerialLock.hpp"

namespace CellularDialer {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

constexpr char kPppd[] = "/usr/sbin/pppd";
constexpr char kChat[] = "/usr/sbin/chat";
constexpr char kPppInterface[] = "ppp0";
constexpr char kPppPidFile[] = "/var/run/ppp0.pid";
constexpr auto kWaitSlice = 50ms;
constexpr auto kEscapeGuard = 1600ms;
constexpr auto kEscapeCooldown = 60s;
constexpr char kRecoveryUnsafe[] = "拨号串口的设备实例、PPP 锁或 ppp0 占用状态已变化";
constexpr size_t kMaxAtResponse = 8192;
constexpr size_t kMaxOutputLine = 2048;

// chat 接管同一拨号串口，错误写到 pppd 的日志描述符。脚本和参数均为常量。
constexpr char kConnectScript[] =
    R"(/usr/sbin/chat -S -s -t 8 REPORT '+CME ERROR' ABORT '+CME ERROR' ABORT 'ERROR' ABORT 'NO CARRIER' )"
    R"(ABORT 'NO DIALTONE' ABORT 'BUSY' '' 'AT+CMEE=1' OK '\c' TIMEOUT '20' )"
    R"(SAY 'CELLULAR_CHAT_DIAL\n\c' '' 'ATD*99#' CONNECT '\c' SAY 'CELLULAR_CHAT_CONNECTED\n\c'; )"
    R"(result=$?; if [ "$result" -ne 0 ]; then printf 'CELLULAR_CHAT_EXIT %s\n' "$result" >&2; fi; exit "$result")";

class Fd {
public:
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;

  int Get() const { return fd_; }
  int Release() { return std::exchange(fd_, -1); }

private:
  int fd_;
};

std::string SystemError(std::string_view description, int number) {
  return std::string(description) + "（系统错误码 " + std::to_string(number) + "）";
}

std::string ReadAttribute(const fs::path &path) {
  std::ifstream input(path);
  std::string value;
  input >> value;
  return value;
}

bool Digits(std::string_view text) {
  return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

bool IsUsbSerialName(std::string_view name) {
  for (const auto prefix : {"ttyUSB"sv, "ttyACM"sv}) {
    if (name.starts_with(prefix) && Digits(name.substr(prefix.size()))) {
      return true;
    }
  }
  return false;
}

bool IsPppOwner(pid_t pid) {
  std::ifstream input(kPppPidFile);
  pid_t owner = -1;
  return (input >> owner) && owner == pid;
}

fs::path PppSerialLockPath(const std::string &path) {
  return fs::path("/var/lock") / ("LCK.." + fs::path(path).filename().string());
}

bool SerialAvailable(int fd, const std::string &path) {
  struct stat serial{};
  struct stat node{};
  return ::fstat(fd, &serial) == 0 && ::stat(path.c_str(), &node) == 0 &&
         serial.st_dev == node.st_dev && serial.st_ino == node.st_ino && serial.st_rdev == node.st_rdev &&
         ::if_nametoindex(kPppInterface) == 0 && errno == ENODEV;
}

std::string_view TrimLine(std::string_view line) {
  const auto first = line.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) {
    return {};
  }
  return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
}

bool Printable(std::string_view line) {
  return std::ranges::all_of(line, [](unsigned char c) { return c >= 0x20 && c <= 0x7e; });
}

std::string_view AtCommandForLog(std::string_view command) {
  constexpr std::array commands{
      "AT"sv, "ATE0"sv, "AT+CMEE=1"sv, "AT+CPIN?"sv, "AT+QNWPREFCFG=\"mode_pref\""sv,
      "AT+QNWPREFCFG=\"mode_pref\",NR5G-SA"sv, "AT+QNWPREFCFG=\"mode_pref\",NR5G-NSA"sv,
      "AT+QNWPREFCFG=\"mode_pref\",LTE"sv,
      "AT+CGDCONT?"sv, "AT+C5GREG?"sv, "AT+CEREG?"sv, "AT+QENG=\"servingcell\""sv,
      "AT+COPS?"sv, "AT+CSQ"sv, "AT+CGACT?"sv, "AT+CGACT=1,1"sv, "+++"sv, "ATH"sv};
  if (std::ranges::find(commands, command) != commands.end()) {
    return command;
  }
  if (command.starts_with("AT+CGDCONT=")) {
    return "AT+CGDCONT=（参数已脱敏）";
  }
  if (command.starts_with("AT+QNWPREFCFG=")) {
    return "AT+QNWPREFCFG=（参数已脱敏）";
  }
  return "（命令已脱敏）";
}

std::string_view AtErrorCode(std::string_view line, std::string_view prefix) {
  if (!line.starts_with(prefix)) {
    return {};
  }
  const auto code = TrimLine(line.substr(prefix.size()));
  return code.size() <= 5 && Digits(code) ? code : std::string_view{};
}

std::string_view AtLineForLog(std::string_view command, std::string_view line) {
  if (line == command) {
    return AtCommandForLog(command);
  }
  if (line == "OK" || line == "ERROR" || line == "NO CARRIER" || line == "NO ANSWER" || line == "BUSY" ||
      line == "+CME ERROR" || line == "+CMS ERROR") {
    return line;
  }
  for (const auto prefix : {"+CME ERROR:"sv, "+CMS ERROR:"sv}) {
    if (line.starts_with(prefix)) {
      return AtErrorCode(line, prefix).empty() ? prefix : line;
    }
  }
  if (line.starts_with("+CGDCONT:")) {
    return "+CGDCONT:（参数已脱敏）";
  }
  if (line.starts_with("+CPIN:")) {
    for (const auto status : {"READY"sv, "NOT READY"sv, "SIM PIN"sv, "SIM PUK"sv, "SIM PIN2"sv, "SIM PUK2"sv}) {
      if (TrimLine(line.substr(6)) == status) {
        return line;
      }
    }
    return "+CPIN:（状态已脱敏）";
  }
  if (AtCommandForLog(command) == command && Printable(line)) {
    for (const auto prefix : {"+QNWPREFCFG:"sv, "+C5GREG:"sv, "+CEREG:"sv, "+QENG:"sv, "+COPS:"sv, "+CSQ:"sv, "+CGACT:"sv}) {
      if (line.starts_with(prefix)) {
        return line;
      }
    }
  }
  return "（回包已脱敏）";
}

// 每次轮询至多等待一个时间片，同时检查同一个绝对截止点和取消信号。
int WaitFor(int fd, short events, Clock::time_point deadline, std::stop_token stop) {
  while (!stop.stop_requested() && Clock::now() < deadline) {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    pollfd descriptor{fd, events, 0};
    const int result = ::poll(&descriptor, 1, static_cast<int>(std::clamp(left, 0ms, kWaitSlice).count()));
    if (result > 0) {
      return descriptor.revents;
    }
    if (result < 0 && errno != EINTR) {
      return -1;
    }
  }
  return 0;
}

std::string_view PppExitReason(int code) {
  switch (code) {
    case 0: return "PPP 链路已结束";
    case 1: return "PPP 组件发生系统错误";
    case 2: return "PPP 启动选项错误";
    case 3: return "PPP 组件运行权限不足";
    case 4: return "内核或设备节点不支持 PPP";
    case 5: return "PPP 子进程收到停止信号";
    case 6: return "拨号串口已占用或无法锁定";
    case 7: return "无法打开拨号串口";
    case 8: return "进入数据模式失败";
    case 10: return "PPP 协商失败";
    case 11: return "PPP 对端认证失败";
    case 12: return "PPP 链路空闲超时";
    case 13: return "PPP 链路达到连接时限";
    case 15: return "PPP 对端未回应保活";
    case 16: return "模组已挂断 PPP 链路";
    case 17: return "PPP 协商检测到串口环回";
    case 19: return "PPP 本端认证失败";
    default: return "PPP 子进程异常退出";
  }
}

int SpawnPpp(const std::string &modem, int writeFd, pid_t &pid) {
  std::array<std::string, 30> arguments = {
      kPppd, modem, "115200", "nodetach", "lock", "modem", "nocrtscts",
      "noauth", "noipdefault", "ipcp-accept-local", "ipcp-accept-remote",
      "nodefaultroute", "noproxyarp", "nomultilink", "noipv6", "nopersist", "maxfail", "1",
      "lcp-echo-interval", "3", "lcp-echo-failure", "3", "unit", "0", "ifname", kPppInterface,
      "logfd", "2", "connect", kConnectScript};
  std::array<char *, arguments.size() + 1> argv{};
  for (size_t i = 0; i < arguments.size(); ++i) {
    argv[i] = arguments[i].data();
  }

  char path[] = "PATH=/usr/sbin:/usr/bin:/sbin:/bin";
  char locale[] = "LC_ALL=C";
  char *environment[] = {path, locale, nullptr};

  posix_spawn_file_actions_t actions;
  int result = ::posix_spawn_file_actions_init(&actions);
  if (result != 0) {
    return result;
  }
  posix_spawnattr_t attributes;
  result = ::posix_spawnattr_init(&attributes);
  if (result != 0) {
    ::posix_spawn_file_actions_destroy(&actions);
    return result;
  }
  const auto setup = [&] {
    sigset_t mask;
    ::sigemptyset(&mask);
    for (const int signal : {SIGHUP, SIGINT, SIGTERM, SIGCHLD}) {
      ::sigaddset(&mask, signal);
    }
    sigset_t empty;
    ::sigemptyset(&empty);
    int status = ::posix_spawnattr_setsigdefault(&attributes, &mask);
    if (!status) status = ::posix_spawnattr_setsigmask(&attributes, &empty);
    if (!status) status = ::posix_spawnattr_setpgroup(&attributes, 0);
    if (!status) status = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    if (!status) status = ::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!status) status = ::posix_spawn_file_actions_adddup2(&actions, writeFd, STDOUT_FILENO);
    if (!status) status = ::posix_spawn_file_actions_adddup2(&actions, writeFd, STDERR_FILENO);
    if (!status) status = ::posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    return status;
  };
  result = setup();
  if (result == 0) {
    result = ::posix_spawn(&pid, kPppd, &actions, &attributes, argv.data(), environment);
  }
  ::posix_spawnattr_destroy(&attributes);
  ::posix_spawn_file_actions_destroy(&actions);
  return result;
}

}  // namespace

std::optional<ModemPort> FindModem(std::string &error) {
  error.clear();
  std::error_code ec;
  const fs::directory_iterator end;
  fs::path device;
  for (fs::directory_iterator entry("/sys/bus/usb/devices", ec); !ec && entry != end; entry.increment(ec)) {
    if (ReadAttribute(entry->path() / "idVendor") != "2c7c" || ReadAttribute(entry->path() / "idProduct") != "0900") {
      continue;
    }
    std::error_code pathError;
    auto candidate = fs::canonical(entry->path(), pathError);
    if (pathError) {
      continue;
    }
    if (!device.empty() && candidate != device) {
      error = "发现多个 2c7c:0900 蜂窝模组，无法确定拨号设备";
      return std::nullopt;
    }
    device = std::move(candidate);
  }
  if (ec) {
    error = "无法枚举 USB 蜂窝模组";
    return std::nullopt;
  }
  if (device.empty()) {
    error = "未发现 2c7c:0900 蜂窝模组";
    return std::nullopt;
  }

  const auto deviceNumber = ReadAttribute(device / "devnum");
  if (deviceNumber.empty()) {
    error = "蜂窝模组的 USB 设备编号尚未就绪";
    return std::nullopt;
  }
  ModemPort port{"", (device / deviceNumber).string()};
  for (fs::directory_iterator entry("/sys/class/tty", ec); !ec && entry != end; entry.increment(ec)) {
    const auto name = entry->path().filename().string();
    if (!IsUsbSerialName(name)) {
      continue;
    }
    std::error_code pathError;
    auto parent = fs::canonical(entry->path() / "device", pathError);
    if (pathError) {
      continue;
    }
    while (parent.has_relative_path() && parent.parent_path() != device) {
      parent = parent.parent_path();
    }
    if (parent.parent_path() != device) {
      continue;
    }
    const auto node = fs::path("/dev") / name;
    if (ReadAttribute(parent / "bInterfaceNumber") != "04" || !fs::is_character_file(node, pathError)) {
      continue;
    }
    if (!port.node.empty()) {
      error = "蜂窝模组的 04 串口对应多个设备节点";
      return std::nullopt;
    }
    port.node = node.string();
  }
  if (ec) {
    error = "无法枚举蜂窝模组串口";
    return std::nullopt;
  }
  if (port.node.empty()) {
    error = "蜂窝模组的 04 控制和拨号串口尚未就绪";
    return std::nullopt;
  }
  return port;
}

AtPort::~AtPort() {
  Close();
}

bool AtRecoveryCooldown::CanSend(std::string_view usbInstance, Clock::time_point now) const {
  return usbInstance != usbInstance_ || !sentAt_ || now - *sentAt_ >= kEscapeCooldown;
}

void AtRecoveryCooldown::Sent(std::string_view usbInstance, Clock::time_point now) {
  usbInstance_ = usbInstance;
  sentAt_ = now;
}

bool AtPort::Open(const std::string &path, std::string &error) {
  return OpenSerial(path, error, {});
}

bool AtPort::OpenSerial(const std::string &path, std::string &error, const std::function<bool()> &ownsLock) {
  Close();
  error.clear();
  Fd fd(::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC));
  if (fd.Get() < 0) {
    error = SystemError("无法打开 AT 串口", errno);
    return false;
  }
  if (::flock(fd.Get(), LOCK_EX | LOCK_NB) < 0) {
    error = SystemError("AT 串口已占用或无法锁定", errno);
    return false;
  }
  int exclusive = 0;
  if (::ioctl(fd.Get(), TIOCGEXCL, &exclusive) < 0) {
    error = SystemError("无法读取 AT 串口独占状态", errno);
    return false;
  }
  if (exclusive != 0) {
    error = "AT 串口已被独占";
    return false;
  }
  int discipline = 0;
  if (::ioctl(fd.Get(), TIOCGETD, &discipline) < 0) {
    error = SystemError("无法读取 AT 串口线路规程", errno);
    return false;
  }
  if (discipline != N_TTY) {
    error = "AT 串口尚未释放数据线路规程";
    return false;
  }
  const auto lockPath = PppSerialLockPath(path);
  if (!SerialAvailable(fd.Get(), path) || (!ownsLock && !PppSerialRecoveryLock::PrepareForOpen(lockPath))) {
    error = "AT 串口已被 PPP 锁定或无法确认设备状态";
    return false;
  }
  const auto canConfigure = [&] {
    return SerialAvailable(fd.Get(), path) &&
           (ownsLock ? ownsLock() : !PppSerialRecoveryLock::IsBusy(lockPath));
  };
  if (!canConfigure()) {
    error = kRecoveryUnsafe;
    return false;
  }
  if (::tcgetattr(fd.Get(), &original_) < 0 || ::ioctl(fd.Get(), TIOCEXCL) < 0) {
    error = SystemError("无法配置 AT 串口独占访问", errno);
    return false;
  }

  auto settings = original_;
  ::cfmakeraw(&settings);
  settings.c_cflag &= ~CRTSCTS;
  settings.c_cflag |= CLOCAL | CREAD;
  ::cfsetispeed(&settings, B115200);
  ::cfsetospeed(&settings, B115200);
  if (!canConfigure() || ::tcsetattr(fd.Get(), TCSANOW, &settings) < 0 ||
      !canConfigure() || ::tcflush(fd.Get(), TCIOFLUSH) < 0) {
    const int number = errno;
    const bool stillOwned = canConfigure();
    error = stillOwned ? SystemError("无法设置 AT 串口波特率或清空缓冲区", number) : kRecoveryUnsafe;
    if (stillOwned) {
      ::tcsetattr(fd.Get(), TCSANOW, &original_);
    }
    ::ioctl(fd.Get(), TIOCNXCL);
    return false;
  }
  fd_ = fd.Release();
  path_ = path;
  ownsLock_ = ownsLock;
  LOG_DEBUG("已打开蜂窝模组 AT 串口 {}", path);
  return true;
}

bool AtPort::CanUseSerial() const {
  return SerialAvailable(fd_, path_) &&
         (ownsLock_ ? ownsLock_() : !PppSerialRecoveryLock::IsBusy(PppSerialLockPath(path_)));
}

AtResponse AtPort::Command(std::string_view command, std::stop_token stop, std::chrono::milliseconds timeout) {
  return Exchange(command, stop, timeout, [this] { return CanUseSerial(); });
}

AtResponse AtPort::Exchange(std::string_view command, std::stop_token stop, std::chrono::milliseconds timeout,
                            const std::function<bool()> &canWrite, const std::function<void()> &onFirstWrite) {
  AtResponse response;
  const auto fail = [&](std::string error, std::string code, bool close) {
    response.error = std::move(error);
    response.errorCode = std::move(code);
    LOG_DEBUG("蜂窝模组 AT 命令 {} 结束，原因={}", AtCommandForLog(command), response.error);
    if (close) {
      Close();
    }
    return response;
  };
  if (fd_ < 0) {
    return fail("AT 串口未打开", "AT_PORT_CLOSED", false);
  }
  const bool escape = command == "+++";
  if ((!escape && !command.starts_with("AT")) || command.size() > 512 || !Printable(command)) {
    return fail("AT 命令格式无效", "AT_INVALID_COMMAND", false);
  }
  if (stop.stop_requested()) {
    return fail("AT 命令已取消", "AT_CANCELLED", false);
  }

  if (escape) {
    // 轮询空描述符只等待静默间隔，期间仍检查取消信号。
    WaitFor(-1, 0, Clock::now() + kEscapeGuard, stop);
    if (stop.stop_requested()) {
      return fail("AT 命令已取消", "AT_CANCELLED", false);
    }
  }
  const auto deadline = Clock::now() + timeout + (escape ? kEscapeGuard : 0ms);
  const auto interrupted = [&](bool incompleteWrite) {
    return stop.stop_requested() ? fail("AT 命令已取消", "AT_CANCELLED", true)
                                : fail("AT 命令等待超时", "AT_TIMEOUT", incompleteWrite);
  };
  if (canWrite && !canWrite()) {
    return fail(kRecoveryUnsafe, "AT_RECOVERY_UNSAFE", false);
  }
  if (::tcflush(fd_, TCIFLUSH) < 0) {
    return fail(SystemError("无法清空 AT 串口接收缓冲区", errno), "AT_IO_ERROR", true);
  }
  LOG_DEBUG("蜂窝模组 AT 发送 {}", AtCommandForLog(command));
  std::string frame(command);
  if (!escape) {
    frame += '\r';
  }
  size_t sent = 0;
  while (sent < frame.size()) {
    const auto ready = WaitFor(fd_, POLLOUT, deadline, stop);
    if (!ready || stop.stop_requested()) {
      return interrupted(sent != 0);
    }
    if (ready < 0 || (ready & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      return fail("AT 串口无法发送数据", "AT_IO_ERROR", true);
    }
    if (canWrite) {
      if (!canWrite()) {
        return fail(kRecoveryUnsafe, "AT_RECOVERY_UNSAFE", false);
      }
      if (stop.stop_requested() || Clock::now() >= deadline) {
        return interrupted(sent != 0);
      }
    }
    const auto length = ::write(fd_, frame.data() + sent, frame.size() - sent);
    if (length > 0) {
      if (sent == 0 && onFirstWrite) {
        onFirstWrite();
      }
      sent += static_cast<size_t>(length);
    } else if (length < 0 && errno != EINTR && errno != EAGAIN) {
      return fail(SystemError("AT 串口发送失败", errno), "AT_IO_ERROR", true);
    }
  }

  if (escape) {
    WaitFor(-1, 0, Clock::now() + kEscapeGuard, stop);
  }
  std::string line;
  std::array<char, 512> buffer;
  size_t received = 0;
  for (;;) {
    const auto ready = WaitFor(fd_, POLLIN, deadline, stop);
    if (!ready || stop.stop_requested()) {
      return interrupted(false);
    }
    if (ready < 0 || (ready & POLLIN) == 0) {
      return fail("AT 串口已断开或无法接收数据", "AT_IO_ERROR", true);
    }
    const auto length = ::read(fd_, buffer.data(), buffer.size());
    if (length < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    }
    if (length <= 0) {
      return fail("AT 串口读取失败或已断开", "AT_IO_ERROR", true);
    }
    for (ssize_t i = 0; i < length; ++i) {
      if (++received > kMaxAtResponse) {
        return fail("AT 串口回包超过长度上限", "AT_RESPONSE_TOO_LONG", true);
      }
      const char c = buffer[i];
      if (c != '\r' && c != '\n') {
        line.push_back(c);
        continue;
      }
      const auto value = TrimLine(line);
      if (!value.empty()) {
        LOG_DEBUG("蜂窝模组 AT 接收 {}", AtLineForLog(command, value));
        if (value == "OK") {
          response.ok = true;
          return response;
        }
        if (value == "ERROR" || value == "NO CARRIER" || value == "NO ANSWER" || value == "BUSY") {
          return fail("模组拒绝 AT 命令", std::string(value), false);
        }
        for (const auto prefix : {"+CME ERROR:"sv, "+CMS ERROR:"sv}) {
          const auto name = prefix.substr(0, prefix.size() - 1);
          if (value == name || value.starts_with(prefix)) {
            const auto code = AtErrorCode(value, prefix);
            // 短信错误与设备错误使用不同编码，避免把同号 CMS 错误解释成 SIM 故障。
            const auto identifier = code.empty() ? name : (name == "+CMS ERROR" ? value : code);
            return fail(std::string("模组返回 ") + std::string(name), std::string(identifier), false);
          }
        }
        if (value != command) {
          if (!response.text.empty()) {
            response.text += '\n';
          }
          response.text += value;
        }
      }
      line.clear();
    }
  }
}

bool AtPort::CanRecover(const ModemPort &port) const {
  std::string error;
  return SerialAvailable(fd_, port.node) && FindModem(error) == port;
}

bool AtPort::CanControl(const ModemPort &port) const {
  std::string error;
  return CanUseSerial() && FindModem(error) == port;
}

AtResponse AtPort::WaitForSim(std::stop_token stop, const std::function<bool()> &canQuery,
                              const std::function<void(const AtResponse &)> &onRetry) {
  while (!stop.stop_requested()) {
    if (!canQuery()) {
      return {.error = kRecoveryUnsafe, .errorCode = "AT_PORT_BUSY"};
    }
    // 单次 CPIN 查询允许慢响应，查询未结束时不补发，也不重复初始化串口。
    const auto next = Clock::now() + kStatusPoll;
    auto response = Command("AT+CPIN?", stop, 5s);
    if (const auto problem = SimProblemIn(response, true)) {
      response.ok = false;
      response.error = problem->reason;
      response.errorCode = problem->code;
    } else if (response.ok || response.errorCode.starts_with("AT_")) {
      return response;
    }
    if (!stop.stop_requested()) {
      onRetry(response);
      WaitFor(-1, 0, next, stop);
    }
  }
  return {.error = "已取消 SIM 卡检查", .errorCode = "AT_CANCELLED"};
}

AtResponse AtPort::PrepareDialing(const ModemPort &port, AtRecoveryCooldown &cooldown, std::stop_token stop) {
  auto attention = Command("AT", stop, kStatusPoll);
  if (attention.ok || attention.errorCode != "AT_TIMEOUT" || stop.stop_requested() || fd_ < 0) {
    return attention;
  }
  if (!cooldown.CanSend(port.usbInstance, Clock::now())) {
    LOG_DEBUG("拨号串口逃逸仍在冷却期，继续等待 AT 响应，串口={}", port.node);
    return attention;
  }
  PppSerialRecoveryLock lock;
  if (!CanRecover(port) || !lock.Acquire(PppSerialLockPath(port.node))) {
    LOG_WARNING("跳过拨号启动串口恢复，无法确认设备实例、PPP 锁或 ppp0 空闲，串口={}", port.node);
    return attention;
  }

  const auto canContinue = [&] { return lock.IsHeld() && CanRecover(port); };
  const auto onEscapeSent = [&] {
    cooldown.Sent(port.usbInstance, Clock::now());
    LOG_INFO("首条 AT 超时，开始发送逃逸命令，串口={}", port.node);
  };
  auto recovered = EscapeToCommandMode(stop, canContinue, onEscapeSent);
  if (recovered.ok) {
    LOG_INFO("拨号串口已恢复 AT 命令模式，继续检查 SIM 卡，串口={}", port.node);
  } else if (!stop.stop_requested()) {
    LOG_WARNING("拨号启动串口恢复失败，串口={}，原因={}", port.node, recovered.error);
  }
  return recovered;
}

AtResponse AtPort::EscapeToCommandMode(std::stop_token stop, const std::function<bool()> &canContinue,
                                       const std::function<void()> &onEscapeSent) {
  if (canContinue && !canContinue()) {
    return {.error = kRecoveryUnsafe, .errorCode = "AT_RECOVERY_UNSAFE"};
  }
  // 部分固件退出数据模式时不返回 OK，以后续 AT 握手确认。
  const auto escape = Exchange("+++", stop, 700ms, canContinue, onEscapeSent);
  if (!escape.ok && escape.errorCode != "AT_TIMEOUT" && escape.errorCode != "NO CARRIER") {
    return escape;
  }
  if (canContinue && !canContinue()) {
    return {.error = kRecoveryUnsafe, .errorCode = "AT_RECOVERY_UNSAFE"};
  }
  auto attention = Exchange("AT", stop, 1500ms, canContinue);
  if (attention.ok && canContinue && !canContinue()) {
    return {.error = kRecoveryUnsafe, .errorCode = "AT_RECOVERY_UNSAFE"};
  }
  return attention;
}

AtResponse AtPort::RecoverCommandMode(const ModemPort &port) {
  std::string error;
  PppSerialRecoveryLock lock;
  if (FindModem(error) != port || ::if_nametoindex(kPppInterface) != 0 ||
      !lock.Acquire(PppSerialLockPath(port.node))) {
    return {.error = "无法独占拨号串口执行恢复", .errorCode = "AT_PORT_BUSY"};
  }
  AtPort at;
  // lock 的生存期覆盖 at，关闭串口还原配置时也必须仍持有本次锁。
  if (!at.OpenSerial(port.node, error, [&lock, &port] {
        std::string detail;
        return lock.IsHeld() && FindModem(detail) == port;
      })) {
    return {.error = std::move(error), .errorCode = "AT_PORT_CLOSED"};
  }
  // 恢复或挂断期间也可能发生串口热插拔、锁替换或新 PPP 会话接管。
  const auto canContinue = [&] { return at.CanUseSerial(); };
  const auto attention = at.Command("AT", {}, 1500ms);
  if (attention.ok || attention.errorCode != "AT_TIMEOUT") {
    return attention;
  }
  const auto ready = at.EscapeToCommandMode({}, canContinue);
  if (!ready.ok) {
    return ready;
  }
  const auto hangup = at.Command("ATH", {}, 2s);
  if (!hangup.ok && hangup.errorCode != "NO CARRIER") {
    return hangup;
  }
  return at.Command("AT", {}, 1500ms);
}

void AtPort::Close() {
  if (fd_ >= 0) {
    if (CanUseSerial()) {
      ::tcsetattr(fd_, TCSANOW, &original_);
    }
    ::ioctl(fd_, TIOCNXCL);
    ::close(std::exchange(fd_, -1));
    ownsLock_ = {};
    path_.clear();
  }
}

PppProcess::~PppProcess() {
  Stop();
  ClearProcess();
}

bool PppProcess::Start(const std::string &modem, std::string &error) {
  error.clear();
  if (IsRunning()) {
    error = "已有自管 PPP 子进程，等待其退出后才能重新拨号";
    return false;
  }
  lastError_.clear();
  dialCommandSent_ = false;
  dataConnected_ = false;
  interfaceSetupFailed_ = false;
  linkFailure_ = false;
  stopping_ = false;
  chatStatus_ = -1;

  const auto fail = [&](std::string reason) {
    lastError_ = reason;
    error = std::move(reason);
    LOG_WARNING("无法开始 PPP 拨号，原因={}", error);
    return false;
  };
  const std::string_view path(modem);
  if (!path.starts_with("/dev/") || !IsUsbSerialName(path.substr(5))) {
    return fail("拨号串口设备节点无效");
  }
  if (::if_nametoindex(kPppInterface) != 0) {
    return fail("ppp0 已被占用");
  }
  for (const auto *program : {kPppd, kChat}) {
    if (::access(program, X_OK) < 0) {
      return fail(SystemError(std::string("PPP 组件不可执行 ") + program, errno));
    }
  }
  if (::access("/dev/ppp", R_OK | W_OK) < 0) {
    return fail(SystemError("无法访问 PPP 设备节点 /dev/ppp", errno));
  }

  int descriptors[2];
  if (::pipe2(descriptors, O_CLOEXEC) < 0) {
    return fail(SystemError("无法建立 PPP 进程输出管道", errno));
  }
  const Fd input(descriptors[0]);
  const Fd output(descriptors[1]);
  // 将重定向的描述符移到标准输入、输出和错误描述符之外。
  Fd readEnd(::fcntl(input.Get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
  const Fd writeEnd(::fcntl(output.Get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
  if (readEnd.Get() < 0 || writeEnd.Get() < 0 || ::fcntl(readEnd.Get(), F_SETFL, O_NONBLOCK) < 0) {
    return fail(SystemError("无法配置 PPP 进程输出管道", errno));
  }
  pid_t child = -1;
  const int result = SpawnPpp(modem, writeEnd.Get(), child);
  if (result != 0) {
    return fail(SystemError("无法启动 PPP 子进程", result));
  }
  pid_ = child;
  outputFd_ = readEnd.Release();
  LOG_INFO("已启动自管 PPP 子进程，串口={}，进程={}", modem, child);
  return true;
}

bool PppProcess::IsRunning() {
  if (pid_ <= 0) {
    return false;
  }
  ReadOutput();

  // 回收前保留子进程号，避免给已被复用的进程组发送信号。
  siginfo_t result{};
  if (::waitid(P_PID, static_cast<id_t>(pid_), &result, WEXITED | WNOHANG | WNOWAIT) < 0) {
    if (errno != ECHILD) {
      return true;
    }
    lastError_ = "PPP 子进程状态已由其他进程管理器回收";
    LOG_WARNING("{}", lastError_);
    ClearProcess();
    return false;
  }
  if (result.si_pid == 0) {
    return true;
  }

  ::kill(-pid_, SIGKILL);
  ReadOutput();
  while (::waitpid(pid_, nullptr, WNOHANG) < 0 && errno == EINTR) {
  }
  if (stopping_) {
    LOG_INFO("自管 PPP 子进程已停止，进程={}", pid_);
    linkFailure_ = false;
  } else {
    const int code = result.si_status;
    const bool normalExit = result.si_code == CLD_EXITED;
    linkFailure_ = normalExit && !interfaceSetupFailed_ &&
                   ((code == 0 && dataConnected_) ||
                    (code == 8 && dialCommandSent_ && chatStatus_ >= 3 && chatStatus_ <= 8) ||
                    (code >= 10 && code <= 13) || (code >= 15 && code <= 17) || code == 19);
    if (!normalExit) {
      lastError_ = "PPP 子进程被信号终止（信号 " + std::to_string(code) + "）";
    } else {
      if (lastError_.empty()) {
        lastError_ = PppExitReason(code);
      }
      lastError_ += "（PPP 退出码 " + std::to_string(code) + "）";
    }
    LOG_WARNING("自管 PPP 子进程已退出，进程={}，原因={}", pid_, lastError_);
  }
  ClearProcess();
  return false;
}

bool PppProcess::DataConnected() {
  ReadOutput();
  return dataConnected_;
}

bool PppProcess::LinkFailure() const {
  return linkFailure_;
}

std::optional<std::string> PppProcess::Ipv4() {
  if (!IsRunning() || stopping_ || interfaceSetupFailed_ || !IsPppOwner(pid_)) {
    return std::nullopt;
  }
  const auto index = ::if_nametoindex(kPppInterface);
  if (index == 0 || (interfaceIndex_ != 0 && index != interfaceIndex_)) {
    return std::nullopt;
  }
  interfaceIndex_ = index;
  const Fd socket(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  if (socket.Get() < 0) {
    return std::nullopt;
  }
  ifreq request{};
  std::memcpy(request.ifr_name, kPppInterface, sizeof(kPppInterface));
  if (::ioctl(socket.Get(), SIOCGIFFLAGS, &request) < 0 ||
      (request.ifr_flags & (IFF_UP | IFF_POINTOPOINT)) != (IFF_UP | IFF_POINTOPOINT) ||
      ::ioctl(socket.Get(), SIOCGIFADDR, &request) < 0 || request.ifr_addr.sa_family != AF_INET) {
    return std::nullopt;
  }
  sockaddr_in ipv4{};
  static_assert(sizeof(ipv4) == sizeof(request.ifr_addr));
  std::memcpy(&ipv4, &request.ifr_addr, sizeof(ipv4));
  const auto host = ntohl(ipv4.sin_addr.s_addr);
  if (host == INADDR_ANY || host == INADDR_BROADCAST || (host >> 24) == 127 || IN_MULTICAST(host)) {
    return std::nullopt;
  }
  char address[INET_ADDRSTRLEN];
  if (!::inet_ntop(AF_INET, &ipv4.sin_addr, address, sizeof(address)) || !IsRunning() ||
      !IsPppOwner(pid_) || ::if_nametoindex(kPppInterface) != index) {
    return std::nullopt;
  }
  return std::string(address);
}

void PppProcess::Stop() {
  CancelProbe();
  if (!IsRunning()) {
    return;
  }
  stopping_ = true;
  // 先让 pppd 自行拆除接口和串口锁，超时后结束整个自管进程组。
  ::kill(pid_, SIGTERM);
  if (!WaitForExit(2s)) {
    ::kill(-pid_, SIGKILL);
    if (!WaitForExit(500ms)) {
      lastError_ = "PPP 子进程收到强制退出信号后仍未完成回收";
      LOG_WARNING("{}，进程={}", lastError_, pid_);
    }
  }
}

std::string PppProcess::LastError() const {
  return lastError_;
}

void PppProcess::CancelProbe() {
  if (probeFd_ >= 0) {
    ::close(std::exchange(probeFd_, -1));
  }
}

std::optional<bool> PppProcess::ProbePeer(const std::string &address, uint16_t port, std::stop_token stop) {
  if (stop.stop_requested() || pid_ <= 0 || interfaceIndex_ == 0 || !IsPppOwner(pid_) ||
      ::if_nametoindex(kPppInterface) != interfaceIndex_) {
    CancelProbe();
    return false;
  }
  if (probeFd_ >= 0) {
    // 在线检查不能为一次 TCP 连接阻塞三秒。只收割已就绪的结果，超时由同一个截止点控制。
    pollfd descriptor{probeFd_, POLLOUT, 0};
    const auto events = ::poll(&descriptor, 1, 0);
    if ((events == 0 || (events < 0 && errno == EINTR)) && Clock::now() < probeDeadline_) {
      return std::nullopt;
    }
    const Fd socket(std::exchange(probeFd_, -1));
    if (events <= 0) {
      LOG_DEBUG("PPP 专网探测等待连接结果超时或失败");
      return false;
    }
    int socketError = 0;
    socklen_t length = sizeof(socketError);
    if (::getsockopt(socket.Get(), SOL_SOCKET, SO_ERROR, &socketError, &length) < 0) {
      socketError = errno;
    }
    if (socketError != 0 || (descriptor.revents & POLLOUT) == 0) {
      LOG_DEBUG("{}", SystemError("PPP 专网探测连接失败", socketError));
      return false;
    }
    return !stop.stop_requested() && Ipv4().has_value();
  }
  sockaddr_in peer{};
  peer.sin_family = AF_INET;
  peer.sin_port = htons(port);
  if (port == 0 || ::inet_pton(AF_INET, address.c_str(), &peer.sin_addr) != 1) {
    LOG_DEBUG("PPP 专网探测地址或端口无效");
    return false;
  }
  Fd socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (socket.Get() < 0) {
    LOG_DEBUG("{}", SystemError("无法创建 PPP 专网探测套接字", errno));
    return false;
  }
  if (::setsockopt(socket.Get(), SOL_SOCKET, SO_BINDTODEVICE, kPppInterface, sizeof(kPppInterface)) < 0) {
    LOG_DEBUG("{}", SystemError("PPP 专网探测无法绑定 ppp0", errno));
    return false;
  }
  if (stop.stop_requested() || !IsPppOwner(pid_) || ::if_nametoindex(kPppInterface) != interfaceIndex_) {
    return false;
  }

  LOG_DEBUG("通过 ppp0 发起专网 TCP 探测，地址={}，端口={}", address, port);
  if (::connect(socket.Get(), reinterpret_cast<const sockaddr *>(&peer), sizeof(peer)) < 0) {
    if (errno != EINPROGRESS && errno != EINTR) {
      LOG_DEBUG("{}", SystemError("PPP 专网探测连接失败", errno));
      return false;
    }
    probeFd_ = socket.Release();
    probeDeadline_ = Clock::now() + 3s;
    return std::nullopt;
  }
  const bool connected = !stop.stop_requested() && Ipv4().has_value();
  LOG_DEBUG("PPP 专网探测{}", connected ? "成功" : "结束时链路已变化或操作已取消");
  return connected;
}

void PppProcess::ReadOutput() {
  if (outputFd_ < 0) {
    return;
  }
  std::array<char, 1024> buffer;
  for (int batch = 0; batch < 64; ++batch) {
    const auto count = ::read(outputFd_, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      if (count == 0 && !outputLine_.empty()) {
        HandleOutput(outputLine_);
        outputLine_.clear();
      }
      return;
    }
    for (ssize_t i = 0; i < count; ++i) {
      const char c = buffer[i];
      if (c == '\n' || c == '\r') {
        HandleOutput(outputLine_);
        outputLine_.clear();
      } else if (outputLine_.size() <= kMaxOutputLine) {
        outputLine_ += c;
      }
    }
  }
}

void PppProcess::HandleOutput(std::string_view line) {
  if (line.size() > kMaxOutputLine || line.empty()) {
    return;
  }
  if (line == "CELLULAR_CHAT_DIAL") {
    dialCommandSent_ = true;
    LOG_DEBUG("蜂窝模组拨号串口发送 ATD*99#");
    return;
  }
  if (line == "CELLULAR_CHAT_CONNECTED") {
    dataConnected_ = true;
    LOG_INFO("蜂窝模组拨号串口接收 CONNECT，开始 PPP 协商");
    return;
  }
  constexpr auto prefix = "CELLULAR_CHAT_EXIT "sv;
  if (line.starts_with(prefix)) {
    const auto code = line.substr(prefix.size());
    int value = -1;
    const auto result = std::from_chars(code.data(), code.data() + code.size(), value);
    if (result.ec == std::errc{} && result.ptr == code.data() + code.size()) {
      chatStatus_ = value;
      if (lastError_.empty()) {
        if (value == 3) {
          lastError_ = dialCommandSent_ ? "等待模组返回 CONNECT 超时" : "拨号串口 AT 初始化超时";
        } else {
          lastError_ = dialCommandSent_ ? "chat 未能进入数据模式" : "拨号串口 AT 初始化失败";
        }
      }
      lastError_ += "（chat 退出码 " + std::to_string(value) + "）";
    }
    return;
  }

  // 只转写已识别的诊断，避免原样记录模组回包、认证信息或运行环境参数。
  if (line == "Failed (+CME ERROR)" && lastError_.find("+CME ERROR:") == std::string::npos) {
    lastError_ = "模组拨号返回 +CME ERROR";
  } else if (line.starts_with("chat: ")) {
    constexpr auto marker = "+CME ERROR:"sv;
    const auto offset = line.find(marker);
    if (offset != std::string_view::npos) {
      const auto code = TrimLine(line.substr(offset + marker.size()));
      if (code.size() <= 6 && Digits(code)) {
        lastError_ = "模组拨号返回 +CME ERROR: " + std::string(code);
      }
    }
  } else if (line == "Failed (ERROR)") {
    lastError_ = "模组拨号返回 ERROR";
  } else if (line == "Failed (NO CARRIER)") {
    lastError_ = "模组拨号返回 NO CARRIER";
  } else if (line == "Failed (NO DIALTONE)") {
    lastError_ = "模组拨号返回 NO DIALTONE";
  } else if (line == "Failed (BUSY)") {
    lastError_ = "模组拨号返回 BUSY";
  } else if (line.starts_with("Using interface ppp0")) {
    LOG_DEBUG("自管 PPP 子进程已分配 ppp0");
  } else if (line.starts_with("Failed to create pid file")) {
    interfaceSetupFailed_ = true;
    lastError_ = "PPP 子进程无法写入接口所有者文件";
    ::kill(pid_, SIGTERM);
  } else if (line.starts_with("Couldn't rename") || line.starts_with("Couldn't create new ppp unit")) {
    interfaceSetupFailed_ = true;
    lastError_ = "PPP 子进程无法独占创建 ppp0";
  }
}

void PppProcess::ClearProcess() {
  CancelProbe();
  pid_ = -1;
  interfaceIndex_ = 0;
  if (outputFd_ >= 0) {
    ::close(std::exchange(outputFd_, -1));
  }
  outputLine_.clear();
}

bool PppProcess::WaitForExit(std::chrono::milliseconds timeout) {
  const auto deadline = Clock::now() + timeout;
  while (IsRunning()) {
    const auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero()) {
      return false;
    }
    std::this_thread::sleep_for(std::min(remaining, Clock::duration(kWaitSlice)));
  }
  return true;
}

}  // namespace CellularDialer
