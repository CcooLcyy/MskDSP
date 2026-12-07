#pragma once

#include <filesystem>

namespace CellularDialer {

class CellularIndicator {
public:
  enum class State { Off, WaitingForIpv4, Ipv4Ready };

  explicit CellularIndicator(std::filesystem::path gpioPath =
                                 "/sys/class/ch943x_io_class/ch943x_iodev0/ch9434a_gpio");

  void Show(State state);

private:
  std::filesystem::path gpioPath_;
  State lastState_{State::Off};
};

}  // namespace CellularDialer
