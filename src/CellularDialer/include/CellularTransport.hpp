#pragma once

#include <sys/types.h>
#include <termios.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace CellularDialer {

struct ModemPort {
  std::string node;
  std::string usbInstance;
  bool operator==(const ModemPort &) const = default;
};

std::optional<ModemPort> FindModem(std::string &error);

struct AtResponse {
  bool ok{false};
  std::string text;
  std::string error;
  std::string errorCode;
};

class AtRecoveryCooldown {
public:
  bool CanSend(std::string_view usbInstance, std::chrono::steady_clock::time_point now) const;
  void Sent(std::string_view usbInstance, std::chrono::steady_clock::time_point now);

private:
  std::string usbInstance_;
  std::optional<std::chrono::steady_clock::time_point> sentAt_;
};

// 串口与 PPP 子进程均由拨号线程独占使用。
class AtPort {
public:
  AtPort() = default;
  ~AtPort();
  AtPort(const AtPort &) = delete;
  AtPort &operator=(const AtPort &) = delete;

  bool Open(const std::string &path, std::string &error);
  AtResponse Command(std::string_view command, std::stop_token stop,
                     std::chrono::milliseconds timeout = std::chrono::seconds(3));
  AtResponse PrepareDialing(const ModemPort &port, AtRecoveryCooldown &cooldown, std::stop_token stop);
  bool CanControl(const ModemPort &port) const;
  AtResponse WaitForSim(std::stop_token stop, const std::function<bool()> &canQuery,
                        const std::function<void(const AtResponse &)> &onRetry);
  AtResponse EscapeToCommandMode(std::stop_token stop, const std::function<bool()> &canContinue = {},
                                 const std::function<void()> &onEscapeSent = {});
  static AtResponse RecoverCommandMode(const ModemPort &port);
  void Close();

private:
  bool OpenSerial(const std::string &path, std::string &error, const std::function<bool()> &ownsLock);
  bool CanUseSerial() const;
  bool CanRecover(const ModemPort &port) const;
  AtResponse Exchange(std::string_view command, std::stop_token stop, std::chrono::milliseconds timeout,
                      const std::function<bool()> &canWrite = {}, const std::function<void()> &onFirstWrite = {});

  int fd_{-1};
  std::string path_;
  std::function<bool()> ownsLock_;
  termios original_{};
};

class PppProcess {
public:
  PppProcess() = default;
  ~PppProcess();
  PppProcess(const PppProcess &) = delete;
  PppProcess &operator=(const PppProcess &) = delete;

  bool Start(const std::string &modem, std::string &error);
  bool IsRunning();
  bool DataConnected();
  bool LinkFailure() const;
  std::optional<std::string> Ipv4();
  void Stop();
  std::string LastError() const;
  // 无结果表示正在连接，下次链路检查时继续，当前调用不等待网络。
  std::optional<bool> ProbePeer(const std::string &address, uint16_t port, std::stop_token stop);
  void CancelProbe();

private:
  void ReadOutput();
  void HandleOutput(std::string_view line);
  void ClearProcess();
  bool WaitForExit(std::chrono::milliseconds timeout);

  pid_t pid_{-1};
  int outputFd_{-1};
  int probeFd_{-1};
  std::chrono::steady_clock::time_point probeDeadline_{};
  unsigned int interfaceIndex_{};
  int chatStatus_{-1};
  bool dialCommandSent_{false};
  bool dataConnected_{false};
  bool interfaceSetupFailed_{false};
  bool linkFailure_{false};
  bool stopping_{false};
  std::string lastError_;
  std::string outputLine_;
};

}  // namespace CellularDialer
