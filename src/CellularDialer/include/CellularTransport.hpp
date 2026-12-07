#pragma once

#include <sys/types.h>
#include <termios.h>

#include <chrono>
#include <cstdint>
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
  static AtResponse RecoverCommandMode(const std::string &path);
  void Close();

private:
  bool OpenSerial(const std::string &path, std::string &error, bool pppLockHeld);

  int fd_{-1};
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
  bool ProbePeer(const std::string &address, uint16_t port, std::stop_token stop);

private:
  void ReadOutput();
  void HandleOutput(std::string_view line);
  void ClearProcess();
  bool WaitForExit(std::chrono::milliseconds timeout);

  pid_t pid_{-1};
  int outputFd_{-1};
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
